#define _GNU_SOURCE
#include "server.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <libdrm/drm_fourcc.h>
#include <libinput.h>
#include <libseat.h>
#include <linux/input-event-codes.h>
#include <linux/netlink.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define DRM_MAX_SEAT_DEVS 64
#define DRM_FB_COUNT      2
#define DRM_MAX_EXTRA_OUTPUTS 3

struct drm_backend;

struct drm_flip_ctx {
    struct drm_backend *drm;
    int extra_idx; /* -1 = primary output, 0..DRM_MAX_EXTRA_OUTPUTS-1 = secondary CRTC */
};

struct drm_extra_output {
    bool active;
    uint32_t connector_id;
    uint32_t crtc_id;
    drmModeModeInfo mode;
    drmModeCrtc *saved_crtc;
    char name[32];
    double scale;
    int active_workspace;
    struct gbm_bo *scanout_bos[DRM_FB_COUNT];
    uint32_t scanout_fbs[DRM_FB_COUNT];
    int scanout_fds[DRM_FB_COUNT];
    int vk_target_id;
    uint32_t back_idx;
    bool page_flip_pending;
    struct drm_flip_ctx flip_ctx;
};

struct seat_dev_entry {
    int fd;
    int dev_id;
    bool used;
};

struct li_dev_entry {
    struct libinput_device *dev;
    char path[280];
    dev_t st_dev;
    ino_t st_ino;
    dev_t st_rdev;
    bool used;
};

struct drm_scanout_slot {
    struct wl_resource *buffer_res;
    struct swm_dmabuf *dma;
    struct swm_syncobj_release *orphaned_syncobj_release;
    uint32_t fb_id;
    bool buffer_destroyed;
    struct wl_listener destroy_listener;
};

struct drm_backend {
    struct swm_backend base;

    /* libseat session & VT management */
    struct libseat *seat;
    struct wl_event_source *seat_ev;
    bool seat_active;
    bool seat_ready;
    struct seat_dev_entry devs[DRM_MAX_SEAT_DEVS];
    struct li_dev_entry li_devs[DRM_MAX_SEAT_DEVS];

    /* DRM / KMS output state */
    int drm_fd;
    int drm_dev_id;
    struct wl_event_source *drm_ev;
    uint32_t connector_id;
    uint32_t crtc_id;
    drmModeModeInfo mode;
    drmModeCrtc *saved_crtc;
    char output_name[32];

    /* VRR / Adaptive Sync, Atomic KMS & DPMS */
    bool vrr_capable;
    uint32_t vrr_prop_id;
    bool vrr_enabled;
    uint32_t dpms_prop_id;
    bool output_off;
    bool output_disconnected;
    bool atomic_capable;
    bool use_atomic;
    int atomic_consecutive_fails;
    uint32_t primary_plane_id;
    uint32_t prop_plane_fb_id;
    uint32_t prop_plane_in_fence_fd;

    /* Double-buffered GBM scanout BOs */
    struct gbm_device *gbm;
    struct gbm_bo *scanout_bos[DRM_FB_COUNT];
    uint32_t scanout_fbs[DRM_FB_COUNT];
    int scanout_fds[DRM_FB_COUNT];
    uint32_t back_idx;
    bool page_flip_pending;
    bool force_linear_scanout;
    struct wl_event_source *flip_watchdog;
    struct drm_flip_ctx primary_flip_ctx;

    /* Simultaneous Multi-CRTC secondary outputs (zero overhead when single-output) */
    struct drm_extra_output extra_outs[DRM_MAX_EXTRA_OUTPUTS];
    int extra_out_count;

    /* Active and pending direct-scanout client buffers (SS3 + GP9) */
    struct drm_scanout_slot scanout_active;
    struct drm_scanout_slot scanout_pending;

    /* Hardware cursor plane (64x64 ARGB8888) */
    struct gbm_bo *cursor_bo;
    bool hw_cursor_ok;
    bool cursor_pos_dirty;

    /* libinput (path backend + Linux inotify hotplug; zero libudev dep) */
    struct libinput *li;
    struct wl_event_source *li_ev;
    int inotify_fd;
    int inotify_wd;
    struct wl_event_source *inotify_ev;
    struct wl_event_source *input_rescan_timer;
    int input_rescan_retries;

    /* DRM hotplug uevent listener (NETLINK_KOBJECT_UEVENT; zero libudev dep) */
    int uevent_fd;
    struct wl_event_source *uevent_ev;

    uint32_t mods;
    bool debug_input;

    /* Touchpad multi-finger swipe gesture state */
    int swipe_fingers;
    double swipe_dx;
    double swipe_dy;
    bool swipe_active;
    bool swipe_forwarded;
};

/* ---------- Hot-Edge Helper ---------- */

static void drm_update_cursor(struct swm_backend *b);

/* ---------- Hardware Cursor (64x64 ARGB8888) ---------- */

static void update_hw_cursor_pos(struct drm_backend *drm) {
    if (!drm->hw_cursor_ok || !drm->seat_active || drm->drm_fd < 0) return;
    struct swm_server *s = drm->base.server;
    if (s->cursor_mode == SWM_CURSOR_HIDDEN) return;
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int px = (int)llround(s->pointer_x * sc) - s->cursor_phys_hot_x;
    int py = (int)llround(s->pointer_y * sc) - s->cursor_phys_hot_y;
    drmModeMoveCursor(drm->drm_fd, drm->crtc_id, px, py);
}

static void drm_update_cursor(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    if (!drm->hw_cursor_ok || !drm->cursor_bo || !drm->seat_active || drm->drm_fd < 0) return;
    struct swm_server *s = drm->base.server;
    if (s->cursor_mode == SWM_CURSOR_HIDDEN) {
        drmModeSetCursor(drm->drm_fd, drm->crtc_id, 0, 0, 0);
        return;
    }
    if (gbm_bo_write(drm->cursor_bo, s->cursor_pixels, sizeof(s->cursor_pixels)) != 0) {
        return;
    }
    uint32_t handle = gbm_bo_get_handle(drm->cursor_bo).u32;
    drmModeSetCursor(drm->drm_fd, drm->crtc_id, handle, SWM_CURSOR_SIZE, SWM_CURSOR_SIZE);
    update_hw_cursor_pos(drm);
}

static void setup_hw_cursor(struct drm_backend *drm) {
    struct swm_server *s = drm->base.server;
    swm_cursor_init(s);

    drm->cursor_bo = gbm_bo_create(drm->gbm, SWM_CURSOR_SIZE, SWM_CURSOR_SIZE,
                                   GBM_FORMAT_ARGB8888,
                                   GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);
    if (!drm->cursor_bo) {
        drm->hw_cursor_ok = false;
        return;
    }

    if (gbm_bo_write(drm->cursor_bo, s->cursor_pixels, sizeof(s->cursor_pixels)) != 0) {
        gbm_bo_destroy(drm->cursor_bo);
        drm->cursor_bo = NULL;
        drm->hw_cursor_ok = false;
        return;
    }

    uint32_t handle = gbm_bo_get_handle(drm->cursor_bo).u32;
    if (drmModeSetCursor(drm->drm_fd, drm->crtc_id, handle,
                         SWM_CURSOR_SIZE, SWM_CURSOR_SIZE) == 0) {
        drm->hw_cursor_ok = true;
        update_hw_cursor_pos(drm);
    } else {
        drm->hw_cursor_ok = false;
    }
}

/* ---------- VRR / Adaptive Sync ---------- */

static void detect_vrr_properties(struct drm_backend *drm) {
    drmModeObjectProperties *cprops = drmModeObjectGetProperties(
        drm->drm_fd, drm->connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (cprops) {
        for (uint32_t i = 0; i < cprops->count_props; i++) {
            drmModePropertyRes *p = drmModeGetProperty(drm->drm_fd, cprops->props[i]);
            if (p) {
                if (strcmp(p->name, "vrr_capable") == 0 && cprops->prop_values[i] != 0) {
                    drm->vrr_capable = true;
                } else if (strcmp(p->name, "DPMS") == 0) {
                    drm->dpms_prop_id = p->prop_id;
                }
                drmModeFreeProperty(p);
            }
        }
        drmModeFreeObjectProperties(cprops);
    }

    drmModeObjectProperties *rprops = drmModeObjectGetProperties(
        drm->drm_fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC);
    if (rprops) {
        for (uint32_t i = 0; i < rprops->count_props; i++) {
            drmModePropertyRes *p = drmModeGetProperty(drm->drm_fd, rprops->props[i]);
            if (p) {
                if (strcmp(p->name, "VRR_ENABLED") == 0) {
                    drm->vrr_prop_id = p->prop_id;
                }
                drmModeFreeProperty(p);
            }
        }
        drmModeFreeObjectProperties(rprops);
    }
}

static void detect_atomic_primary_plane(struct drm_backend *drm) {
    drm->primary_plane_id = 0;
    drm->prop_plane_fb_id = 0;
    drm->prop_plane_in_fence_fd = 0;
    if (!drm->use_atomic || drm->drm_fd < 0 || drm->crtc_id == 0) return;

    drmModeRes *res = drmModeGetResources(drm->drm_fd);
    if (!res) return;
    int crtc_idx = -1;
    for (int i = 0; i < res->count_crtcs; i++) {
        if (res->crtcs[i] == drm->crtc_id) {
            crtc_idx = i;
            break;
        }
    }
    drmModeFreeResources(res);
    if (crtc_idx < 0 || crtc_idx >= 32) return;

    drmModePlaneRes *pres = drmModeGetPlaneResources(drm->drm_fd);
    if (!pres) return;

    uint32_t fallback_plane = 0, fallback_fb_prop = 0, fallback_fence_prop = 0;
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlane *pl = drmModeGetPlane(drm->drm_fd, pres->planes[i]);
        if (!pl) continue;
        if ((pl->possible_crtcs & (1u << (unsigned)crtc_idx)) != 0 &&
            (pl->crtc_id == drm->crtc_id || pl->crtc_id == 0)) {
            drmModeObjectProperties *props = drmModeObjectGetProperties(
                drm->drm_fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
            if (props) {
                bool is_primary = false;
                uint32_t fb_prop = 0, fence_prop = 0;
                for (uint32_t j = 0; j < props->count_props; j++) {
                    drmModePropertyRes *p = drmModeGetProperty(drm->drm_fd, props->props[j]);
                    if (!p) continue;
                    if (strcmp(p->name, "type") == 0 && props->prop_values[j] == DRM_PLANE_TYPE_PRIMARY) {
                        is_primary = true;
                    } else if (strcmp(p->name, "FB_ID") == 0) {
                        fb_prop = p->prop_id;
                    } else if (strcmp(p->name, "IN_FENCE_FD") == 0) {
                        fence_prop = p->prop_id;
                    }
                    drmModeFreeProperty(p);
                }
                drmModeFreeObjectProperties(props);
                if (is_primary && fb_prop != 0) {
                    if (pl->crtc_id == drm->crtc_id) {
                        drm->primary_plane_id = pl->plane_id;
                        drm->prop_plane_fb_id = fb_prop;
                        drm->prop_plane_in_fence_fd = fence_prop;
                        drmModeFreePlane(pl);
                        break;
                    }
                    if (fallback_plane == 0) {
                        fallback_plane = pl->plane_id;
                        fallback_fb_prop = fb_prop;
                        fallback_fence_prop = fence_prop;
                    }
                }
            }
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pres);

    if (drm->primary_plane_id == 0 && fallback_plane != 0) {
        drm->primary_plane_id = fallback_plane;
        drm->prop_plane_fb_id = fallback_fb_prop;
        drm->prop_plane_in_fence_fd = fallback_fence_prop;
    }
}

static void wait_sync_file_fd(int fd) {
    if (fd < 0) return;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr;
    do {
        pr = poll(&pfd, 1, 1000);
    } while (pr < 0 && errno == EINTR);
}

static int drm_flip_commit(struct drm_backend *drm, uint32_t fb_id, int in_fence_fd) {
    if (drm->use_atomic && drm->primary_plane_id != 0 && drm->prop_plane_fb_id != 0) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        if (req) {
            int r = drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                             drm->prop_plane_fb_id, fb_id);
            if (r >= 0 && in_fence_fd >= 0 && drm->prop_plane_in_fence_fd != 0) {
                r = drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                             drm->prop_plane_in_fence_fd,
                                             (uint64_t)(int64_t)in_fence_fd);
            }
            if (r >= 0) {
                int ret = drmModeAtomicCommit(drm->drm_fd, req,
                                              DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK,
                                              &drm->primary_flip_ctx);
                int err = (ret != 0) ? (errno ? errno : EIO) : 0;
                drmModeAtomicFree(req);
                if (ret == 0) {
                    drm->atomic_consecutive_fails = 0;
                    return 0;
                }
                if (err == EBUSY || err == EAGAIN) return -EBUSY;
                /* Transient atomic errors fall back for this frame; only suspend atomic
                 * after repeated consecutive failures, and re-enable on VT resume/modeset. */
                drm->atomic_consecutive_fails++;
                if (drm->atomic_consecutive_fails >= 3) {
                    swm_log(SWM_LOG_WARN, "drm",
                            "atomic KMS flip failed %d times (%s); suspending atomic until VT resume/modeset",
                            drm->atomic_consecutive_fails, strerror(err));
                    drm->use_atomic = false;
                } else {
                    swm_log(SWM_LOG_DEBUG, "drm",
                            "atomic KMS flip transient error (%s); falling back to legacy flip for this frame",
                            strerror(err));
                }
            } else {
                drmModeAtomicFree(req);
            }
        }
    }
    wait_sync_file_fd(in_fence_fd);
    int ret = drmModePageFlip(drm->drm_fd, drm->crtc_id, fb_id,
                              DRM_MODE_PAGE_FLIP_EVENT, &drm->primary_flip_ctx);
    if (ret == 0) return 0;
    int err = (ret < 0 && ret != -1) ? -ret : (errno ? errno : EIO);
    return -err;
}

static void refresh_drm_output_heads(struct drm_backend *drm, bool probe) {
    struct swm_server *s = drm->base.server;
    if (!s || drm->drm_fd < 0) return;
    drmModeRes *res = drmModeGetResources(drm->drm_fd);
    if (!res) return;

    int count = 0;
    int32_t next_x = 0;
    for (int i = 0; i < res->count_connectors && count < SWM_MAX_OUTPUT_HEADS; i++) {
        drmModeConnector *c = probe
            ? drmModeGetConnector(drm->drm_fd, res->connectors[i])
            : drmModeGetConnectorCurrent(drm->drm_fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            struct swm_output_head *h = &s->output_heads[count];
            memset(h, 0, sizeof(*h));
            char cname[32];
            swm_drm_format_connector_name(c->connector_type, c->connector_type_id,
                                          cname, sizeof(cname));
            snprintf(h->name, sizeof(h->name), "%s", cname);
            snprintf(h->description, sizeof(h->description), "DRM %s (%ux%u)",
                     cname, c->modes[0].hdisplay, c->modes[0].vdisplay);
            snprintf(h->make, sizeof(h->make), "DRM");
            snprintf(h->model, sizeof(h->model), "%s", cname);
            h->connector_id = c->connector_id;
            h->phys_w_mm = (int32_t)c->mmWidth;
            h->phys_h_mm = (int32_t)c->mmHeight;
            bool is_primary = (c->connector_id == drm->connector_id);
            int extra_match = -1;
            for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
                if (drm->extra_outs[e].active && drm->extra_outs[e].connector_id == c->connector_id) {
                    extra_match = e;
                    break;
                }
            }
            h->enabled = is_primary || (extra_match >= 0);
            h->crtc_id = is_primary ? drm->crtc_id
                : (extra_match >= 0 ? drm->extra_outs[extra_match].crtc_id : 0);
            h->active_workspace = is_primary
                ? (s->layout.active_ws ? s->layout.active_ws->index : 0)
                : (extra_match >= 0 ? drm->extra_outs[extra_match].active_workspace : count);
            h->focused = (count == s->active_output_idx) && h->enabled;
            h->x = next_x;
            h->y = 0;
            double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
            const struct swm_output_rule *orule = swm_config_match_output_rule(&s->config, h->name);
            if (orule && orule->has_scale) {
                sc = orule->scale;
            }
            (void)swm_output_scale_lookup(s, h->name, &sc);
            h->scale = sc;
            h->transform = WL_OUTPUT_TRANSFORM_NORMAL;
            h->adaptive_sync = h->enabled && drm->vrr_enabled;

            const drmModeModeInfo *active_mode = is_primary
                ? &drm->mode
                : (extra_match >= 0 ? &drm->extra_outs[extra_match].mode : NULL);
            int mcnt = 0;
            h->current_mode_idx = 0;
            for (int m = 0; m < c->count_modes && mcnt < SWM_MAX_HEAD_MODES; m++) {
                h->modes[mcnt].width = c->modes[m].hdisplay;
                h->modes[mcnt].height = c->modes[m].vdisplay;
                h->modes[mcnt].refresh_mhz = (int32_t)c->modes[m].vrefresh * 1000;
                h->modes[mcnt].preferred = (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) != 0;
                if (active_mode &&
                    c->modes[m].hdisplay == active_mode->hdisplay &&
                    c->modes[m].vdisplay == active_mode->vdisplay &&
                    c->modes[m].vrefresh == active_mode->vrefresh) {
                    h->current_mode_idx = mcnt;
                }
                mcnt++;
            }
            h->mode_count = mcnt;
            int32_t lw = (int32_t)llround((double)c->modes[0].hdisplay / (sc > 0.0 ? sc : 1.0));
            next_x += lw > 0 ? lw : c->modes[0].hdisplay;
            count++;
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    s->output_head_count = count;
    bool any_focused = false;
    int primary_head_idx = -1;
    for (int i = 0; i < count; i++) {
        if (s->output_heads[i].focused) any_focused = true;
        if (s->output_heads[i].connector_id == drm->connector_id) primary_head_idx = i;
    }
    if (!any_focused && primary_head_idx >= 0) {
        s->output_heads[primary_head_idx].focused = true;
        s->active_output_idx = primary_head_idx;
    }
    swm_outputs_sync_globals(s);
    swm_output_mgmt_notify_all(s);
}

static void update_vrr_state(struct drm_backend *drm, bool fullscreen_active) {
    if (!drm->vrr_capable || drm->vrr_prop_id == 0 || !drm->seat_active) return;
    struct swm_server *s = drm->base.server;
    bool want = false;
    if (s->config.vrr_mode == SWM_VRR_ON) want = true;
    else if (s->config.vrr_mode == SWM_VRR_AUTO) want = fullscreen_active;

    if (want != drm->vrr_enabled) {
        if (drmModeObjectSetProperty(drm->drm_fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC,
                                     drm->vrr_prop_id, want ? 1u : 0u) == 0) {
            drm->vrr_enabled = want;
        }
    }
}

/* ---------- Zero-Copy Fullscreen Direct Scanout ---------- */

static void on_scanout_slot_buf_destroy(struct wl_listener *listener, void *data) {
    struct drm_scanout_slot *slot = wl_container_of(listener, slot, destroy_listener);
    (void)data;
    wl_list_remove(&slot->destroy_listener.link);
    wl_list_init(&slot->destroy_listener.link);
    if (slot->dma && slot->dma->pending_syncobj_release) {
        /* Transfer explicit-sync release onto scanout slot so it signals only on page-flip retirement */
        if (slot->orphaned_syncobj_release) {
            swm_syncobj_release_signal_and_free(slot->orphaned_syncobj_release);
        }
        slot->orphaned_syncobj_release = slot->dma->pending_syncobj_release;
        slot->dma->pending_syncobj_release = NULL;
    }
    slot->buffer_res = NULL;
    slot->dma = NULL;
    slot->buffer_destroyed = true;
}

static void init_scanout_slot(struct drm_scanout_slot *slot) {
    memset(slot, 0, sizeof(*slot));
    slot->destroy_listener.notify = on_scanout_slot_buf_destroy;
    wl_list_init(&slot->destroy_listener.link);
}

static void release_scanout_slot(struct drm_backend *drm, struct drm_scanout_slot *slot,
                                 struct drm_scanout_slot *other) {
    if (slot->fb_id == 0) return;
    if (!slot->buffer_destroyed && slot->dma) {
        wl_list_remove(&slot->destroy_listener.link);
        wl_list_init(&slot->destroy_listener.link);
        if (slot->dma->scanout_refs > 0) {
            slot->dma->scanout_refs--;
        }
        if (slot->dma->scanout_refs == 0 && slot->dma->release_pending && slot->buffer_res) {
            slot->dma->release_pending = false;
            wl_buffer_send_release(slot->buffer_res);
        }
        if (slot->dma->scanout_refs == 0 && slot->dma->pending_syncobj_release) {
            swm_syncobj_release_signal_and_free(slot->dma->pending_syncobj_release);
            slot->dma->pending_syncobj_release = NULL;
        }
    } else if (slot->buffer_destroyed && drm->drm_fd >= 0) {
        bool still_held = (other && other->fb_id == slot->fb_id);
        if (!still_held) {
            drmModeRmFB(drm->drm_fd, slot->fb_id);
        }
    }
    if (slot->orphaned_syncobj_release) {
        bool still_held = (other && other->fb_id == slot->fb_id);
        if (still_held && !other->orphaned_syncobj_release) {
            other->orphaned_syncobj_release = slot->orphaned_syncobj_release;
        } else {
            swm_syncobj_release_signal_and_free(slot->orphaned_syncobj_release);
        }
        slot->orphaned_syncobj_release = NULL;
    }
    slot->buffer_res = NULL;
    slot->dma = NULL;
    slot->fb_id = 0;
    slot->buffer_destroyed = false;
}

static void pin_scanout_slot(struct drm_scanout_slot *slot, struct wl_resource *buf_res,
                             struct swm_dmabuf *dma, uint32_t fb_id) {
    slot->buffer_res = buf_res;
    slot->dma = dma;
    slot->orphaned_syncobj_release = NULL;
    slot->fb_id = fb_id;
    slot->buffer_destroyed = false;
    dma->scanout_refs++;
    wl_resource_add_destroy_listener(buf_res, &slot->destroy_listener);
}

static void promote_pending_scanout(struct drm_backend *drm) {
    release_scanout_slot(drm, &drm->scanout_active, &drm->scanout_pending);
    if (drm->scanout_pending.fb_id != 0) {
        drm->scanout_active.buffer_res = drm->scanout_pending.buffer_res;
        drm->scanout_active.dma = drm->scanout_pending.dma;
        drm->scanout_active.orphaned_syncobj_release = drm->scanout_pending.orphaned_syncobj_release;
        drm->scanout_active.fb_id = drm->scanout_pending.fb_id;
        drm->scanout_active.buffer_destroyed = drm->scanout_pending.buffer_destroyed;
        if (drm->scanout_pending.buffer_res && !drm->scanout_pending.buffer_destroyed) {
            wl_list_remove(&drm->scanout_pending.destroy_listener.link);
            wl_list_init(&drm->scanout_pending.destroy_listener.link);
            wl_resource_add_destroy_listener(drm->scanout_active.buffer_res,
                                             &drm->scanout_active.destroy_listener);
        }
        drm->scanout_pending.buffer_res = NULL;
        drm->scanout_pending.dma = NULL;
        drm->scanout_pending.orphaned_syncobj_release = NULL;
        drm->scanout_pending.fb_id = 0;
        drm->scanout_pending.buffer_destroyed = false;
    } else if (drm->base.server) {
        drm->base.server->direct_scanout_active = false;
    }
}

static uint32_t ensure_dmabuf_drm_fb(struct drm_backend *drm, struct swm_dmabuf *dma) {
    if (dma->drm_fb_id != 0) return dma->drm_fb_id;
    if (dma->drm_scanout_failed || dma->n_planes != 1 || dma->fds[0] < 0) return 0;

    uint32_t handle = 0;
    if (drmPrimeFDToHandle(drm->drm_fd, dma->fds[0], &handle) != 0 || handle == 0) {
        dma->drm_scanout_failed = true;
        return 0;
    }

    /* Use opaque XRGB/XBGR for fullscreen scanout compatibility across DRM drivers */
    uint32_t fmt = dma->format;
    if (fmt == DRM_FORMAT_ARGB8888) fmt = DRM_FORMAT_XRGB8888;
    else if (fmt == DRM_FORMAT_ABGR8888) fmt = DRM_FORMAT_XBGR8888;

    uint32_t handles[4] = { handle, 0, 0, 0 };
    uint32_t pitches[4] = { dma->strides[0], 0, 0, 0 };
    uint32_t offsets[4] = { dma->offsets[0], 0, 0, 0 };
    uint64_t mods[4]    = { dma->modifier, 0, 0, 0 };
    uint32_t fb_id = 0;
    int ret = -1;

    if (dma->modifier != DRM_FORMAT_MOD_INVALID) {
        ret = drmModeAddFB2WithModifiers(drm->drm_fd, dma->width, dma->height,
                                         fmt, handles, pitches, offsets, mods,
                                         &fb_id, DRM_MODE_FB_MODIFIERS);
    }
    if (ret != 0) {
        ret = drmModeAddFB2(drm->drm_fd, dma->width, dma->height,
                            fmt, handles, pitches, offsets, &fb_id, 0);
    }

    /* Release local GEM handle (kernel keeps a reference while FB exists) */
    struct drm_gem_close close_req = { .handle = handle };
    ioctl(drm->drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);

    if (ret != 0 || fb_id == 0) {
        dma->drm_scanout_failed = true;
        return 0;
    }
    dma->drm_fb_id = fb_id;
    dma->drm_fd = drm->drm_fd;
    return fb_id;
}

static bool try_direct_scanout(struct drm_backend *drm) {
    struct swm_server *s = drm->base.server;
    if (!s->config.direct_scanout || drm->extra_out_count > 0 || s->show_hotkeys ||
        s->layout.overview_active || s->session_lock_active) {
        return false;
    }
    /* If software cursor fallback is required, we must composite via Vulkan */
    if (!drm->hw_cursor_ok) return false;

    struct swm_view *fs = swm_layout_fullscreen_view(&s->layout);
    if (!fs || !fs->mapped || !fs->surface || !fs->surface->current_buffer) {
        return false;
    }
    /* Subsurfaces, Y-inverted buffers, viewport crops/scales, DnD icons, IME popups,
     * CSD crops, or active popups need Vulkan composition */
    if (!wl_list_empty(&fs->surface->subsurfaces) || fs->surface->is_y_inverted ||
        fs->surface->has_vp_src || fs->surface->has_vp_dst ||
        s->dnd_icon != NULL || !wl_list_empty(&s->im_popups)) {
        return false;
    }
    if (fs->has_geom && (fs->geom_x != 0 || fs->geom_y != 0)) {
        return false;
    }
    struct swm_popup *pop;
    wl_list_for_each(pop, &s->popups, link) {
        if (pop->mapped) return false;
    }
    if (!swm_buffer_is_dmabuf(fs->surface->current_buffer)) {
        return false;
    }
    struct swm_dmabuf *dma = swm_dmabuf_from_resource(fs->surface->current_buffer);
    if (!dma || dma->width != drm->mode.hdisplay || dma->height != drm->mode.vdisplay) {
        return false;
    }
    if (fs->has_geom) {
        int32_t bscale = fs->surface->buffer_scale > 0 ? fs->surface->buffer_scale : 1;
        if ((fs->geom_w > 0 && (uint64_t)fs->geom_w * (uint64_t)bscale != (uint64_t)dma->width) ||
            (fs->geom_h > 0 && (uint64_t)fs->geom_h * (uint64_t)bscale != (uint64_t)dma->height)) {
            return false;
        }
    }

    uint32_t fb_id = ensure_dmabuf_drm_fb(drm, dma);
    if (fb_id == 0) return false;
    if (fs->surface->syncobj && !swm_syncobj_surface_wait_acquire(fs->surface, 2000000ULL)) {
        return false;
    }

    int ret = drmModePageFlip(drm->drm_fd, drm->crtc_id, fb_id,
                              DRM_MODE_PAGE_FLIP_EVENT, &drm->primary_flip_ctx);
    if (ret != 0) {
        int err = (ret < 0 && ret != -1) ? -ret : errno;
        if (err != EBUSY && err != EAGAIN) {
            dma->drm_scanout_failed = true;
        }
        return false;
    }
    pin_scanout_slot(&drm->scanout_pending, fs->surface->current_buffer, dma, fb_id);
    s->direct_scanout_active = true;
    drm->page_flip_pending = true;
    drm->base.present_deferred = true;
    s->host_frame_pending = true;
    if (drm->flip_watchdog) {
        wl_event_source_timer_update(drm->flip_watchdog, 500);
    }
    return true;
}

/* ---------- DRM Page-Flip Event Handler ---------- */

static void on_page_flip(int fd, unsigned int frame, unsigned int sec,
                         unsigned int usec, void *data) {
    struct drm_flip_ctx *fctx = data;
    if (!fctx || !fctx->drm) return;
    struct drm_backend *drm = fctx->drm;
    (void)fd; (void)frame; (void)sec; (void)usec;
    if (fctx->extra_idx >= 0 && fctx->extra_idx < DRM_MAX_EXTRA_OUTPUTS) {
        drm->extra_outs[fctx->extra_idx].page_flip_pending = false;
        return;
    }
    if (drm->flip_watchdog) {
        wl_event_source_timer_update(drm->flip_watchdog, 0);
    }
    promote_pending_scanout(drm);
    drm->page_flip_pending = false;
    if (drm->seat_active) {
        drm->base.present_deferred = false;
    }
    swm_on_host_frame_done(drm->base.server);
}

static void scan_input_devices(struct drm_backend *drm, bool log_new);
static void schedule_input_rescan(struct drm_backend *drm, int retries);

static int on_flip_watchdog(void *data) {
    struct drm_backend *drm = data;
    struct swm_server *s = drm->base.server;
    if (!drm->page_flip_pending) return 0;

    s->diag_flip_timeouts++;
    swm_log(SWM_LOG_WARN, "drm",
            "page flip watchdog expired (timeouts=%llu, post-suspend recovery); restoring CRTC",
            (unsigned long long)s->diag_flip_timeouts);
    release_scanout_slot(drm, &drm->scanout_pending, &drm->scanout_active);
    release_scanout_slot(drm, &drm->scanout_active, NULL);
    drm->page_flip_pending = false;
    s->host_frame_pending = false;
    if (drm->seat_active && !drm->output_off && !drm->output_disconnected) {
        drm->base.present_deferred = false;
        if (drm->drm_fd >= 0 && drm->scanout_fbs[0] != 0) {
            uint32_t front = 1u - drm->back_idx;
            if (drm->dpms_prop_id != 0) {
                drmModeConnectorSetProperty(drm->drm_fd, drm->connector_id, drm->dpms_prop_id,
                                            DRM_MODE_DPMS_ON);
            }
            if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[front],
                               0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "watchdog drmModeSetCrtc failed: %s", strerror(errno));
            }
            drm_update_cursor(&drm->base);
        }
        if (drm->li) {
            scan_input_devices(drm, false);
            schedule_input_rescan(drm, 3);
        }
        swm_schedule_redraw(s);
    }
    return 0;
}

static int on_drm_event(int fd, uint32_t mask, void *data) {
    struct drm_backend *drm = data;
    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
        swm_log(SWM_LOG_ERROR, "drm", "DRM fd error/hangup (mask=0x%x); shutting down", mask);
        if (drm && drm->base.server) {
            drm->base.server->fatal_exit_code = 1;
            drm->base.server->running = false;
            wl_display_terminate(drm->base.server->display);
        }
        return 0;
    }
    drmEventContext ev = {
        .version = 2,
        .page_flip_handler = on_page_flip,
    };
    if (drmHandleEvent(fd, &ev) != 0 && errno != EAGAIN && errno != EINTR) {
        swm_log(SWM_LOG_WARN, "drm", "drmHandleEvent failed: %s", strerror(errno));
    }
    return 0;
}

/* ---------- libinput Integration (Zero libudev, inotify Hotplug) ---------- */

static int open_restricted(const char *path, int flags, void *user_data) {
    struct drm_backend *drm = user_data;
    (void)flags;
    if (!drm->seat || !drm->seat_active) return -EACCES;

    int fd = -1;
    int dev_id = libseat_open_device(drm->seat, path, &fd);
    if (dev_id < 0 || fd < 0) {
        int saved = errno;
        if (dev_id >= 0) libseat_close_device(drm->seat, dev_id);
        if (fd >= 0) close(fd);
        swm_log(SWM_LOG_WARN, "drm", "open_restricted(%s) failed: %s", path, strerror(saved));
        return -(saved ? saved : EIO);
    }
    /* Ensure non-blocking + CLOEXEC regardless of seat backend defaults */
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (!drm->devs[i].used) {
            drm->devs[i].used = true;
            drm->devs[i].fd = fd;
            drm->devs[i].dev_id = dev_id;
            return fd;
        }
    }
    libseat_close_device(drm->seat, dev_id);
    close(fd);
    return -EMFILE;
}

static void close_restricted(int fd, void *user_data) {
    struct drm_backend *drm = user_data;
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->devs[i].used && drm->devs[i].fd == fd) {
            if (drm->seat) {
                libseat_close_device(drm->seat, drm->devs[i].dev_id);
            }
            drm->devs[i].used = false;
            drm->devs[i].fd = -1;
            break;
        }
    }
    close(fd);
}

static const struct libinput_interface li_iface = {
    .open_restricted = open_restricted,
    .close_restricted = close_restricted,
};

static void configure_li_device(struct drm_backend *drm, struct libinput_device *dev) {
    const struct swm_config *cfg = &drm->base.server->config;
    if (libinput_device_config_tap_get_finger_count(dev) > 0) {
        libinput_device_config_tap_set_enabled(
            dev, cfg->tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
    }
    if (libinput_device_config_scroll_has_natural_scroll(dev)) {
        libinput_device_config_scroll_set_natural_scroll_enabled(dev, cfg->natural_scroll ? 1 : 0);
    }
    if (libinput_device_config_accel_is_available(dev)) {
        libinput_device_config_accel_set_speed(dev, cfg->accel_speed);
    }
}

static int on_libinput_event(int fd, uint32_t mask, void *data);

static void reset_swipe_state(struct drm_backend *drm) {
    if (drm->swipe_forwarded) {
        drm->swipe_forwarded = false;
        swm_pointer_gesture_swipe_end(drm->base.server, swm_now_ms(), true);
    }
    drm->swipe_active = false;
    drm->swipe_fingers = 0;
    drm->swipe_dx = 0.0;
    drm->swipe_dy = 0.0;
}

static void remove_li_device_slot(struct drm_backend *drm, int idx, bool call_libinput_remove) {
    if (idx < 0 || idx >= DRM_MAX_SEAT_DEVS || !drm->li_devs[idx].used) return;
    struct libinput_device *dev = drm->li_devs[idx].dev;
    bool had_ptr = dev && libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER);

    /* Clear slot before libinput_path_remove_device so any queued
     * LIBINPUT_EVENT_DEVICE_REMOVED callback never double-unrefs this entry. */
    drm->li_devs[idx].dev = NULL;
    drm->li_devs[idx].path[0] = '\0';
    drm->li_devs[idx].st_dev = 0;
    drm->li_devs[idx].st_ino = 0;
    drm->li_devs[idx].st_rdev = 0;
    drm->li_devs[idx].used = false;

    if (had_ptr && (drm->swipe_active || drm->swipe_forwarded)) {
        reset_swipe_state(drm);
    }
    if (dev) {
        if (call_libinput_remove && drm->li) {
            libinput_path_remove_device(dev);
        }
        libinput_device_unref(dev);
    }
}

static void remove_li_device_by_path(struct drm_backend *drm, const char *path) {
    if (!path) return;
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->li_devs[i].used && strcmp(drm->li_devs[i].path, path) == 0) {
            if (drm->debug_input) {
                swm_log(SWM_LOG_DEBUG, "drm", "input removed: %s", path);
            }
            remove_li_device_slot(drm, i, true);
            break;
        }
    }
}

static void remove_li_device_entry(struct drm_backend *drm, struct libinput_device *dev) {
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->li_devs[i].used && drm->li_devs[i].dev == dev) {
            remove_li_device_slot(drm, i, false);
            break;
        }
    }
}

/* Idempotent, order-independent reconciliation of one /dev/input/eventN path
 * against live stat() (st_dev, st_ino, st_rdev). Immune to stale queued
 * remove/add events arriving out of order across inotify and netlink on thaw. */
static bool reconcile_li_device_path(struct drm_backend *drm, const char *path,
                                     bool log_new, bool expect_present) {
    if (!drm->li || !path) return true;

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) {
        remove_li_device_by_path(drm, path);
        return !expect_present;
    }

    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->li_devs[i].used && strcmp(drm->li_devs[i].path, path) == 0) {
            bool same_node = swm_input_node_same(
                (uint64_t)drm->li_devs[i].st_dev,
                (uint64_t)drm->li_devs[i].st_ino,
                (uint64_t)drm->li_devs[i].st_rdev,
                (uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_rdev);
            if (same_node) {
                configure_li_device(drm, drm->li_devs[i].dev);
                return true;
            }
            if (drm->debug_input) {
                swm_log(SWM_LOG_DEBUG, "drm", "input replaced: %s (old ino=%lu -> new ino=%lu)",
                        path, (unsigned long)drm->li_devs[i].st_ino,
                        (unsigned long)st.st_ino);
            }
            remove_li_device_slot(drm, i, true);
            break;
        }
    }

    struct libinput_device *dev = libinput_path_add_device(drm->li, path);
    if (!dev) return !expect_present;

    configure_li_device(drm, dev);
    bool stored = false;
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (!drm->li_devs[i].used) {
            drm->li_devs[i].used = true;
            drm->li_devs[i].dev = libinput_device_ref(dev);
            drm->li_devs[i].st_dev = st.st_dev;
            drm->li_devs[i].st_ino = st.st_ino;
            drm->li_devs[i].st_rdev = st.st_rdev;
            snprintf(drm->li_devs[i].path, sizeof(drm->li_devs[i].path), "%s", path);
            stored = true;
            break;
        }
    }
    if (!stored) {
        swm_log(SWM_LOG_WARN, "drm", "input: device table full (%d), dropping %s",
                DRM_MAX_SEAT_DEVS, path);
        libinput_path_remove_device(dev);
        return true;
    }
    if (log_new || drm->debug_input) {
        bool has_kbd = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD);
        bool has_ptr = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER);
        if (has_kbd || has_ptr) {
            swm_log(SWM_LOG_INFO, "drm", "input: %s (%s, kbd=%d ptr=%d)",
                    libinput_device_get_name(dev), path,
                    has_kbd ? 1 : 0, has_ptr ? 1 : 0);
        }
    }
    return true;
}

static void prune_stale_li_devices(struct drm_backend *drm) {
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (!drm->li_devs[i].used) continue;
        struct stat st;
        if (stat(drm->li_devs[i].path, &st) != 0 || !S_ISCHR(st.st_mode) ||
            !swm_input_node_same((uint64_t)drm->li_devs[i].st_dev,
                                 (uint64_t)drm->li_devs[i].st_ino,
                                 (uint64_t)drm->li_devs[i].st_rdev,
                                 (uint64_t)st.st_dev, (uint64_t)st.st_ino,
                                 (uint64_t)st.st_rdev)) {
            if (drm->debug_input) {
                swm_log(SWM_LOG_DEBUG, "drm", "input pruned stale: %s", drm->li_devs[i].path);
            }
            remove_li_device_slot(drm, i, true);
        }
    }
}

static void scan_input_devices(struct drm_backend *drm, bool log_new) {
    if (!drm->li) return;
    prune_stale_li_devices(drm);
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!swm_input_evdev_name_valid(ent->d_name)) continue;
        char path[280];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        reconcile_li_device_path(drm, path, log_new, false);
    }
    closedir(dir);
}

static void schedule_input_rescan(struct drm_backend *drm, int retries) {
    if (!drm->input_rescan_timer || !drm->seat_active) return;
    if (retries > drm->input_rescan_retries) {
        drm->input_rescan_retries = retries;
    }
    wl_event_source_timer_update(drm->input_rescan_timer, 200);
}

static int on_input_rescan_timer(void *data) {
    struct drm_backend *drm = data;
    if (!drm->li || !drm->seat_active) {
        drm->input_rescan_retries = 0;
        return 0;
    }
    scan_input_devices(drm, false);
    on_libinput_event(0, 0, drm);
    if (drm->input_rescan_retries > 1) {
        drm->input_rescan_retries--;
        wl_event_source_timer_update(drm->input_rescan_timer, 200);
    } else {
        drm->input_rescan_retries = 0;
    }
    return 0;
}

static int on_inotify_event(int fd, uint32_t mask, void *data) {
    struct drm_backend *drm = data;
    (void)mask;
    _Alignas(struct inotify_event) char buf[4096];
    bool overflow = false;
    bool need_retry = false;
    bool touched_li = false;

    for (;;) {
        ssize_t len = read(fd, buf, sizeof(buf));
        if (len <= 0) break;
        if (!drm->li || !drm->seat_active) continue;

        ssize_t off = 0;
        while (off < len) {
            struct inotify_event *ev = (struct inotify_event *)(void *)(buf + off);
            if (ev->mask & IN_Q_OVERFLOW) {
                overflow = true;
            } else if (ev->len > 0 && swm_input_evdev_name_valid(ev->name)) {
                char path[280];
                snprintf(path, sizeof(path), "/dev/input/%s", ev->name);
                bool expect_present = (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB)) != 0;
                if (!reconcile_li_device_path(drm, path, false, expect_present)) {
                    need_retry = true;
                }
                touched_li = true;
            }
            off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ev->len;
        }
    }
    if (overflow && drm->li && drm->seat_active) {
        scan_input_devices(drm, false);
        touched_li = true;
        need_retry = true;
    }
    if (touched_li && drm->li && drm->seat_active) {
        on_libinput_event(0, 0, drm);
    }
    if (need_retry && drm->li && drm->seat_active) {
        schedule_input_rescan(drm, 5);
    }
    return 0;
}

static void handle_li_key(struct drm_backend *drm, struct libinput_event_keyboard *kev) {
    struct swm_server *s = drm->base.server;
    uint32_t key = libinput_event_keyboard_get_key(kev);
    enum libinput_key_state kstate = libinput_event_keyboard_get_key_state(kev);
    bool pressed = (kstate == LIBINPUT_KEY_STATE_PRESSED);
    uint32_t seat_cnt = libinput_event_keyboard_get_seat_key_count(kev);
    if ((pressed && seat_cnt != 1u) || (!pressed && seat_cnt != 0u)) {
        return; /* Ignore duplicate key events across multiple attached keyboards */
    }

    xkb_keycode_t kc = key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(s->xkb_state, kc);

    xkb_state_update_key(s->xkb_state, kc, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    uint32_t prev_group = s->mods_group;
    s->mods_depressed = xkb_state_serialize_mods(s->xkb_state, XKB_STATE_MODS_DEPRESSED);
    s->mods_latched   = xkb_state_serialize_mods(s->xkb_state, XKB_STATE_MODS_LATCHED);
    s->mods_locked    = xkb_state_serialize_mods(s->xkb_state, XKB_STATE_MODS_LOCKED);
    s->mods_group     = xkb_state_serialize_layout(s->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    if (s->mods_group != prev_group) {
        swm_ipc_mark_dirty(s);
    }

    uint32_t mods = 0;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_ALT;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_SUPER;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_SHIFT;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_CTRL;
    drm->mods = mods;

    swm_seat_send_modifiers(s);

    if (drm->debug_input && !s->session_lock_active) {
        char kname[64] = { 0 };
        xkb_keysym_get_name(sym, kname, sizeof(kname));
        swm_log(SWM_LOG_DEBUG, "drm-key", "evdev=%u pressed=%d sym=0x%x(%s) mods=0x%x cfg_mod=0x%x",
                key, pressed ? 1 : 0, (unsigned)sym, kname, mods, s->config.mod_mask);
    }

    /* Bare-metal VT switching: Ctrl+Alt+F1..F12 (or XF86Switch_VT_1..12) */
    if (pressed && drm->seat) {
        int vt = 0;
        if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
            vt = (int)(sym - XKB_KEY_XF86Switch_VT_1) + 1;
        } else if ((mods & (SWM_MOD_CTRL | SWM_MOD_ALT)) == (SWM_MOD_CTRL | SWM_MOD_ALT) &&
                   sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) {
            vt = (int)(sym - XKB_KEY_F1) + 1;
        }
        if (vt > 0) {
            libseat_switch_session(drm->seat, vt);
            return;
        }
    }

    swm_handle_compositor_key(s, key, pressed ? 1u : 0u, sym, mods);
}

static void handle_li_motion(struct drm_backend *drm, double nx, double ny, uint32_t time_ms) {
    struct swm_server *s = drm->base.server;
    if (nx < 0.0) nx = 0.0;
    if (ny < 0.0) ny = 0.0;
    if (nx > s->layout.viewport_w - 1.0) nx = s->layout.viewport_w - 1.0;
    if (ny > s->layout.viewport_h - 1.0) ny = s->layout.viewport_h - 1.0;

    swm_hot_edge_update(s, nx, ny);
    swm_seat_pointer_motion(s, time_ms, nx, ny);
    if (drm->hw_cursor_ok) {
        drm->cursor_pos_dirty = true;
    } else {
        swm_schedule_redraw(s);
    }
}

static void handle_li_button(struct drm_backend *drm, struct libinput_event_pointer *pev) {
    struct swm_server *s = drm->base.server;
    uint32_t btn = libinput_event_pointer_get_button(pev);
    uint32_t st  = (libinput_event_pointer_get_button_state(pev) == LIBINPUT_BUTTON_STATE_PRESSED)
        ? 1u : 0u;
    uint32_t time_ms = libinput_event_pointer_get_time(pev);

    if (swm_handle_mod_button(s, btn, st, drm->mods)) {
        return;
    }

    swm_seat_pointer_button(s, time_ms, btn, st);
}

static void handle_li_axis(struct drm_backend *drm, enum libinput_event_type type,
                           struct libinput_event_pointer *pev) {
    struct swm_server *s = drm->base.server;
    uint32_t time_ms = libinput_event_pointer_get_time(pev);
    uint32_t wl_src = WL_POINTER_AXIS_SOURCE_WHEEL;
    bool is_wheel = false;
    bool is_finger = false;
    if (type == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL) {
        wl_src = WL_POINTER_AXIS_SOURCE_WHEEL;
        is_wheel = true;
    } else if (type == LIBINPUT_EVENT_POINTER_SCROLL_FINGER) {
        wl_src = WL_POINTER_AXIS_SOURCE_FINGER;
        is_finger = true;
    } else {
        wl_src = WL_POINTER_AXIS_SOURCE_CONTINUOUS;
    }

    if (s->session_lock_active) {
        if (libinput_event_pointer_has_axis(pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)) {
            double dx = libinput_event_pointer_get_scroll_value(
                pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL);
            int32_t v120 = is_wheel
                ? (int32_t)llround(libinput_event_pointer_get_scroll_value_v120(
                      pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL))
                : 0;
            bool is_stop = is_finger && (dx == 0.0);
            swm_seat_pointer_axis_ex(s, time_ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     dx, wl_src, v120, is_stop);
        }
        if (libinput_event_pointer_has_axis(pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)) {
            double dy = libinput_event_pointer_get_scroll_value(
                pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
            int32_t v120 = is_wheel
                ? (int32_t)llround(libinput_event_pointer_get_scroll_value_v120(
                      pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL))
                : 0;
            bool is_stop = is_finger && (dy == 0.0);
            swm_seat_pointer_axis_ex(s, time_ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     dy, wl_src, v120, is_stop);
        }
        return;
    }

    bool mod_held = (s->config.mod_mask != 0 &&
                     (drm->mods & s->config.mod_mask) == s->config.mod_mask);
    if (libinput_event_pointer_has_axis(pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)) {
        double dx = libinput_event_pointer_get_scroll_value(
            pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL);
        if (mod_held || s->layout.overview_active || !s->pointer_focus) {
            if (dx != 0.0) {
                swm_layout_scroll_delta(&s->layout, dx * 6.0);
                swm_schedule_redraw(s);
            }
        } else {
            int32_t v120 = is_wheel
                ? (int32_t)llround(libinput_event_pointer_get_scroll_value_v120(
                      pev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL))
                : 0;
            bool is_stop = is_finger && (dx == 0.0);
            swm_seat_pointer_axis_ex(s, time_ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     dx, wl_src, v120, is_stop);
        }
    }
    if (libinput_event_pointer_has_axis(pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)) {
        double dy = libinput_event_pointer_get_scroll_value(
            pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
        if (mod_held) {
            if (dy != 0.0) {
                swm_layout_scroll_delta(&s->layout, dy * 6.0);
                swm_schedule_redraw(s);
            }
        } else {
            int32_t v120 = is_wheel
                ? (int32_t)llround(libinput_event_pointer_get_scroll_value_v120(
                      pev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL))
                : 0;
            bool is_stop = is_finger && (dy == 0.0);
            swm_seat_pointer_axis_ex(s, time_ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     dy, wl_src, v120, is_stop);
        }
    }
}

static void handle_li_swipe_begin(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (s->session_lock_active || s->show_hotkeys) {
        drm->swipe_active = false;
        drm->swipe_forwarded = false;
        return;
    }
    int fingers = libinput_event_gesture_get_finger_count(gev);
    if (fingers == 3 || fingers == 4) {
        drm->swipe_active = true;
        drm->swipe_forwarded = false;
        drm->swipe_fingers = fingers;
        drm->swipe_dx = 0.0;
        drm->swipe_dy = 0.0;
    } else {
        drm->swipe_active = false;
        drm->swipe_forwarded = true;
        swm_pointer_gesture_swipe_begin(s, libinput_event_gesture_get_time(gev),
                                        (uint32_t)(fingers > 0 ? fingers : 0));
    }
}

static void handle_li_swipe_update(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (s->session_lock_active || s->show_hotkeys) return;
    if (drm->swipe_forwarded) {
        swm_pointer_gesture_swipe_update(s, libinput_event_gesture_get_time(gev),
                                         libinput_event_gesture_get_dx(gev),
                                         libinput_event_gesture_get_dy(gev));
        return;
    }
    if (!drm->swipe_active) return;
    drm->swipe_dx += libinput_event_gesture_get_dx(gev);
    drm->swipe_dy += libinput_event_gesture_get_dy(gev);
}

static void handle_li_swipe_end(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (drm->swipe_forwarded) {
        drm->swipe_forwarded = false;
        swm_pointer_gesture_swipe_end(s, libinput_event_gesture_get_time(gev),
                                      libinput_event_gesture_get_cancelled(gev) != 0);
        return;
    }
    if (!drm->swipe_active) return;
    drm->swipe_active = false;

    if (s->session_lock_active || s->show_hotkeys ||
        libinput_event_gesture_get_cancelled(gev)) {
        return;
    }

    const double threshold = 45.0;
    double dx = drm->swipe_dx;
    double dy = drm->swipe_dy;
    double adx = fabs(dx);
    double ady = fabs(dy);
    if (adx < threshold && ady < threshold) return;

    if (drm->swipe_fingers == 4) {
        if (ady >= adx) {
            if ((dy < 0.0 && !s->layout.overview_active) ||
                (dy > 0.0 && s->layout.overview_active)) {
                swm_execute_action(s, SWM_ACT_TOGGLE_OVERVIEW, NULL);
            }
        }
        return;
    }

    /* 3-finger Niri-style 2D navigation (respects natural_scroll) */
    double dir_sign = s->config.natural_scroll ? -1.0 : 1.0;
    if (adx >= ady) {
        enum swm_action_type act = (dx * dir_sign > 0.0)
            ? SWM_ACT_FOCUS_RIGHT : SWM_ACT_FOCUS_LEFT;
        swm_execute_action(s, act, NULL);
    } else {
        enum swm_action_type act = (dy * dir_sign > 0.0)
            ? SWM_ACT_WORKSPACE_DOWN : SWM_ACT_WORKSPACE_UP;
        swm_execute_action(s, act, NULL);
    }
}

static void handle_li_pinch_begin(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (s->session_lock_active || s->show_hotkeys) return;
    int fingers = libinput_event_gesture_get_finger_count(gev);
    swm_pointer_gesture_pinch_begin(s, libinput_event_gesture_get_time(gev),
                                    (uint32_t)(fingers > 0 ? fingers : 0));
}

static void handle_li_pinch_update(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (s->session_lock_active || s->show_hotkeys) return;
    swm_pointer_gesture_pinch_update(s, libinput_event_gesture_get_time(gev),
                                     libinput_event_gesture_get_dx(gev),
                                     libinput_event_gesture_get_dy(gev),
                                     libinput_event_gesture_get_scale(gev),
                                     libinput_event_gesture_get_angle_delta(gev));
}

static void handle_li_pinch_end(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    swm_pointer_gesture_pinch_end(s, libinput_event_gesture_get_time(gev),
                                  libinput_event_gesture_get_cancelled(gev) != 0);
}

static void handle_li_hold_begin(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    if (s->session_lock_active || s->show_hotkeys) return;
    int fingers = libinput_event_gesture_get_finger_count(gev);
    swm_pointer_gesture_hold_begin(s, libinput_event_gesture_get_time(gev),
                                   (uint32_t)(fingers > 0 ? fingers : 0));
}

static void handle_li_hold_end(struct drm_backend *drm, struct libinput_event_gesture *gev) {
    struct swm_server *s = drm->base.server;
    swm_idle_notify_activity(s);
    swm_pointer_gesture_hold_end(s, libinput_event_gesture_get_time(gev),
                                 libinput_event_gesture_get_cancelled(gev) != 0);
}

static void drm_set_output_power(struct swm_backend *b, bool on);

static int on_libinput_event(int fd, uint32_t mask, void *data) {
    struct drm_backend *drm = data;
    struct swm_server *s = drm->base.server;
    (void)fd; (void)mask;

    if (libinput_dispatch(drm->li) != 0) return 0;

    struct libinput_event *ev;
    while ((ev = libinput_get_event(drm->li)) != NULL) {
        enum libinput_event_type type = libinput_event_get_type(ev);
        if (drm->output_off) {
            switch (type) {
            case LIBINPUT_EVENT_KEYBOARD_KEY:
            case LIBINPUT_EVENT_POINTER_MOTION:
            case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE:
            case LIBINPUT_EVENT_POINTER_BUTTON:
            case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
            case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
            case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS:
            case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:
            case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
            case LIBINPUT_EVENT_GESTURE_SWIPE_END:
            case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:
            case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
            case LIBINPUT_EVENT_GESTURE_PINCH_END:
            case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN:
            case LIBINPUT_EVENT_GESTURE_HOLD_END:
                drm_set_output_power(&drm->base, true);
                break;
            default:
                break;
            }
        }
        switch (type) {
        case LIBINPUT_EVENT_DEVICE_ADDED:
            configure_li_device(drm, libinput_event_get_device(ev));
            break;
        case LIBINPUT_EVENT_DEVICE_REMOVED:
            remove_li_device_entry(drm, libinput_event_get_device(ev));
            break;
        case LIBINPUT_EVENT_KEYBOARD_KEY:
            handle_li_key(drm, libinput_event_get_keyboard_event(ev));
            break;
        case LIBINPUT_EVENT_POINTER_MOTION: {
            struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
            double dx = libinput_event_pointer_get_dx(p);
            double dy = libinput_event_pointer_get_dy(p);
            handle_li_motion(drm, s->pointer_x + dx, s->pointer_y + dy,
                             libinput_event_pointer_get_time(p));
            break;
        }
        case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
            struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
            double ax = libinput_event_pointer_get_absolute_x_transformed(
                p, (uint32_t)s->layout.viewport_w);
            double ay = libinput_event_pointer_get_absolute_y_transformed(
                p, (uint32_t)s->layout.viewport_h);
            handle_li_motion(drm, ax, ay, libinput_event_pointer_get_time(p));
            break;
        }
        case LIBINPUT_EVENT_POINTER_BUTTON:
            handle_li_button(drm, libinput_event_get_pointer_event(ev));
            break;
        case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
        case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
        case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS:
            handle_li_axis(drm, type, libinput_event_get_pointer_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:
            handle_li_swipe_begin(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
            handle_li_swipe_update(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_SWIPE_END:
            handle_li_swipe_end(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:
            handle_li_pinch_begin(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
            handle_li_pinch_update(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_PINCH_END:
            handle_li_pinch_end(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN:
            handle_li_hold_begin(drm, libinput_event_get_gesture_event(ev));
            break;
        case LIBINPUT_EVENT_GESTURE_HOLD_END:
            handle_li_hold_end(drm, libinput_event_get_gesture_event(ev));
            break;
        default:
            break;
        }
        libinput_event_destroy(ev);
    }
    if (drm->cursor_pos_dirty) {
        drm->cursor_pos_dirty = false;
        update_hw_cursor_pos(drm);
    }
    return 0;
}

/* ---------- libseat Callbacks ---------- */

static bool drm_switch_output_internal(struct drm_backend *drm, const char *name,
                                       bool probe, bool force_remodeset, bool refresh_heads);

static void on_seat_enable(struct libseat *seat, void *data) {
    struct drm_backend *drm = data;
    (void)seat;
    drm->seat_active = true;
    drm->seat_ready = true;
    drm->output_off = false;
    drm->base.present_deferred = false;
    if (drm->li) {
        /* Remove devices that vanished or were re-enumerated while VT was inactive */
        prune_stale_li_devices(drm);
        libinput_resume(drm->li);
        /* Pick up any input devices hotplugged while VT was switched away (SS7) + delayed retries */
        scan_input_devices(drm, false);
        schedule_input_rescan(drm, 3);
    }
    if (drm->drm_fd >= 0 && drm->scanout_fbs[0] != 0) {
        if (drm->output_disconnected) {
            if (!drm_switch_output_internal(drm, NULL, true, true, true)) {
                drm->base.present_deferred = true;
            }
            return;
        }
        /* Re-try atomic KMS after VT resume if hardware is atomic-capable */
        if (drm->atomic_capable && !drm->use_atomic) {
            drm->use_atomic = true;
            drm->atomic_consecutive_fails = 0;
            detect_atomic_primary_plane(drm);
        }
        if (drm->dpms_prop_id != 0) {
            drmModeConnectorSetProperty(drm->drm_fd, drm->connector_id,
                                        drm->dpms_prop_id, DRM_MODE_DPMS_ON);
        }
        uint32_t front = 1u - drm->back_idx;
        if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[front],
                           0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
            swm_log(SWM_LOG_WARN, "drm",
                    "on_seat_enable drmModeSetCrtc failed (%s); falling back to output reprobe",
                    strerror(errno));
            if (!drm_switch_output_internal(drm, NULL, true, true, true)) {
                drm->output_disconnected = true;
                drm->base.present_deferred = true;
            }
            return;
        }
        release_scanout_slot(drm, &drm->scanout_pending, &drm->scanout_active);
        release_scanout_slot(drm, &drm->scanout_active, NULL);
        if (drm->base.server) {
            drm->base.server->direct_scanout_active = false;
        }
        if (drm->cursor_bo && drm->hw_cursor_ok) {
            drm_update_cursor(&drm->base);
        }
        if (drm->flip_watchdog) {
            wl_event_source_timer_update(drm->flip_watchdog, 0);
        }
        drm->page_flip_pending = false;
        drm->base.server->host_frame_pending = false;
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            struct drm_extra_output *eo = &drm->extra_outs[e];
            if (eo->active && eo->scanout_fbs[0] != 0) {
                uint32_t efront = 1u - eo->back_idx;
                if (drmModeSetCrtc(drm->drm_fd, eo->crtc_id, eo->scanout_fbs[efront],
                                   0, 0, &eo->connector_id, 1, &eo->mode) != 0) {
                    swm_log(SWM_LOG_WARN, "drm",
                            "on_seat_enable secondary drmModeSetCrtc(%s) failed: %s",
                            eo->name, strerror(errno));
                }
                eo->page_flip_pending = false;
            }
        }
        swm_schedule_redraw(drm->base.server);
    }
}

static void on_seat_disable(struct libseat *seat, void *data) {
    struct drm_backend *drm = data;
    struct swm_server *s = drm->base.server;
    drm->seat_active = false;
    if (drm->flip_watchdog) {
        wl_event_source_timer_update(drm->flip_watchdog, 0);
    }
    drm->page_flip_pending = false;
    drm->base.present_deferred = true;
    s->host_frame_pending = false;
    drm->mods = 0;
    swm_seat_reset_modifiers(s);
    if (s->drag_view) {
        s->drag_view = NULL;
        s->drag_mode = SWM_DRAG_NONE;
    }
    if (swm_dnd_is_active(s)) {
        swm_dnd_cancel(s);
    }
    s->pressed_buttons = 0;
    drm->swipe_active = false;
    drm->swipe_forwarded = false;
    drm->swipe_fingers = 0;
    drm->swipe_dx = 0.0;
    drm->swipe_dy = 0.0;
    uint32_t now_ms = swm_now_ms();
    swm_pointer_gesture_swipe_end(s, now_ms, true);
    swm_pointer_gesture_pinch_end(s, now_ms, true);
    swm_pointer_gesture_hold_end(s, now_ms, true);
    if (drm->input_rescan_timer) {
        wl_event_source_timer_update(drm->input_rescan_timer, 0);
        drm->input_rescan_retries = 0;
    }
    if (drm->li) {
        libinput_suspend(drm->li);
    }
    libseat_disable_seat(seat);
}

static const struct libseat_seat_listener seat_listener = {
    .enable_seat = on_seat_enable,
    .disable_seat = on_seat_disable,
};

static int on_seat_event(int fd, uint32_t mask, void *data) {
    struct drm_backend *drm = data;
    (void)fd;
    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
        swm_log(SWM_LOG_ERROR, "drm", "libseat fd error/hangup (mask=0x%x); shutting down", mask);
        drm->base.server->fatal_exit_code = 1;
        drm->base.server->running = false;
        wl_display_terminate(drm->base.server->display);
        return 0;
    }
    if (libseat_dispatch(drm->seat, 0) < 0) {
        swm_log(SWM_LOG_ERROR, "drm", "libseat_dispatch failed: %s; shutting down", strerror(errno));
        drm->base.server->fatal_exit_code = 1;
        drm->base.server->running = false;
        wl_display_terminate(drm->base.server->display);
    }
    return 0;
}

/* ---------- DRM Mode & Scanout Setup ---------- */

static drmModeModeInfo select_connector_mode(const drmModeConnector *conn,
                                             int req_w, int req_h, int req_hz) {
    drmModeModeInfo mode = conn->modes[0];
    bool found = false;
    if (req_w > 0 && req_h > 0) {
        int best_hz = 0;
        for (int i = 0; i < conn->count_modes; i++) {
            const drmModeModeInfo *m = &conn->modes[i];
            if (m->hdisplay == (uint16_t)req_w && m->vdisplay == (uint16_t)req_h) {
                if (req_hz > 0 && abs((int)m->vrefresh - req_hz) <= 1) {
                    mode = *m;
                    found = true;
                    break;
                }
                if ((int)m->vrefresh > best_hz) {
                    best_hz = (int)m->vrefresh;
                    mode = *m;
                    found = true;
                }
            }
        }
    }
    if (!found) {
        for (int i = 0; i < conn->count_modes; i++) {
            if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
                mode = conn->modes[i];
                break;
            }
        }
    }
    return mode;
}

static uint32_t pick_crtc_for_connector_excluding(int drm_fd, const drmModeRes *res,
                                                  const drmModeConnector *conn,
                                                  const uint32_t *used_crtcs, int used_cnt) {
    if (conn->encoder_id) {
        drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoder_id);
        if (enc) {
            uint32_t cand = enc->crtc_id;
            drmModeFreeEncoder(enc);
            if (cand != 0) {
                bool busy = false;
                for (int u = 0; u < used_cnt; u++) {
                    if (used_crtcs[u] == cand) { busy = true; break; }
                }
                if (!busy) return cand;
            }
        }
    }
    for (int i = 0; i < conn->count_encoders; i++) {
        drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoders[i]);
        if (!enc) continue;
        for (int c = 0; c < res->count_crtcs && c < 32; c++) {
            if ((enc->possible_crtcs & (1u << c)) == 0) continue;
            uint32_t cand = res->crtcs[c];
            bool busy = false;
            for (int u = 0; u < used_cnt; u++) {
                if (used_crtcs[u] == cand) { busy = true; break; }
            }
            if (!busy) {
                drmModeFreeEncoder(enc);
                return cand;
            }
        }
        drmModeFreeEncoder(enc);
    }
    return 0;
}

static uint32_t pick_crtc_for_connector(int drm_fd, const drmModeRes *res,
                                        const drmModeConnector *conn) {
    return pick_crtc_for_connector_excluding(drm_fd, res, conn, NULL, 0);
}

static void free_scanout_fb_set(int drm_fd, struct gbm_bo *bos[DRM_FB_COUNT],
                                uint32_t fbs[DRM_FB_COUNT], int fds[DRM_FB_COUNT]) {
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        if (fbs[i] && drm_fd >= 0) drmModeRmFB(drm_fd, fbs[i]);
        fbs[i] = 0;
        if (fds[i] >= 0) close(fds[i]);
        fds[i] = -1;
        if (bos[i]) gbm_bo_destroy(bos[i]);
        bos[i] = NULL;
    }
}

static bool alloc_scanout_fb_set(struct drm_backend *drm, uint32_t w, uint32_t h,
                                 struct gbm_bo *bos[DRM_FB_COUNT],
                                 uint32_t fbs[DRM_FB_COUNT],
                                 int fds[DRM_FB_COUNT],
                                 struct swm_drm_fb_desc descs[DRM_FB_COUNT],
                                 bool force_linear) {
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        bos[i] = NULL;
        fbs[i] = 0;
        fds[i] = -1;
    }

    bool want_linear = force_linear || (getenv("WLS_WM_LINEAR_SCANOUT") != NULL);

    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        struct gbm_bo *bo = NULL;
        uint32_t fb_id = 0;
        uint32_t stride = 0;
        uint32_t offset = 0;
        uint64_t mod = DRM_FORMAT_MOD_INVALID;

        /* Prefer single-plane tiled scanout BOs for lower GPU memory bandwidth/power */
        if (!want_linear) {
            struct gbm_bo *tiled = gbm_bo_create(
                drm->gbm, w, h, GBM_FORMAT_XRGB8888,
                GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
            if (tiled) {
                if (gbm_bo_get_plane_count(tiled) == 1) {
                    uint32_t handle = gbm_bo_get_handle(tiled).u32;
                    stride = gbm_bo_get_stride(tiled);
                    offset = gbm_bo_get_offset(tiled, 0);
                    mod    = gbm_bo_get_modifier(tiled);

                    uint32_t handles[4] = { handle, 0, 0, 0 };
                    uint32_t pitches[4] = { stride, 0, 0, 0 };
                    uint32_t offsets[4] = { offset, 0, 0, 0 };
                    uint64_t mods[4]    = { mod, 0, 0, 0 };
                    if (mod != DRM_FORMAT_MOD_INVALID &&
                        drmModeAddFB2WithModifiers(drm->drm_fd, w, h, DRM_FORMAT_XRGB8888,
                                                   handles, pitches, offsets, mods,
                                                   &fb_id, DRM_MODE_FB_MODIFIERS) == 0) {
                        bo = tiled;
                    }
                }
                if (!bo) {
                    gbm_bo_destroy(tiled);
                    want_linear = true;
                }
            } else {
                want_linear = true;
            }
        }

        if (!bo) {
            bo = gbm_bo_create(
                drm->gbm, w, h, GBM_FORMAT_XRGB8888,
                GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
            if (!bo) {
                swm_log(SWM_LOG_ERROR, "drm", "gbm_bo_create failed for scanout[%u] (%ux%u)", i, w, h);
                free_scanout_fb_set(drm->drm_fd, bos, fbs, fds);
                return false;
            }
            uint32_t handle = gbm_bo_get_handle(bo).u32;
            stride = gbm_bo_get_stride(bo);
            offset = gbm_bo_get_offset(bo, 0);
            mod    = gbm_bo_get_modifier(bo);

            uint32_t handles[4] = { handle, 0, 0, 0 };
            uint32_t pitches[4] = { stride, 0, 0, 0 };
            uint32_t offsets[4] = { offset, 0, 0, 0 };
            uint64_t mods[4]    = { mod, 0, 0, 0 };
            int ret = -1;
            if (mod != DRM_FORMAT_MOD_INVALID) {
                ret = drmModeAddFB2WithModifiers(drm->drm_fd, w, h, DRM_FORMAT_XRGB8888,
                                                 handles, pitches, offsets, mods,
                                                 &fb_id, DRM_MODE_FB_MODIFIERS);
            }
            if (ret != 0) {
                ret = drmModeAddFB2(drm->drm_fd, w, h, DRM_FORMAT_XRGB8888,
                                    handles, pitches, offsets, &fb_id, 0);
            }
            if (ret != 0) {
                swm_log(SWM_LOG_ERROR, "drm", "drmModeAddFB2 failed for scanout[%u]", i);
                gbm_bo_destroy(bo);
                free_scanout_fb_set(drm->drm_fd, bos, fbs, fds);
                return false;
            }
        }

        bos[i] = bo;
        fbs[i] = fb_id;

        int fd = gbm_bo_get_fd(bo);
        if (fd < 0) {
            swm_log(SWM_LOG_ERROR, "drm", "gbm_bo_get_fd failed");
            free_scanout_fb_set(drm->drm_fd, bos, fbs, fds);
            return false;
        }
        fds[i] = fd;

        descs[i] = (struct swm_drm_fb_desc){
            .dmabuf_fd = fd,
            .width = w,
            .height = h,
            .stride = stride,
            .offset = offset,
            .drm_format = DRM_FORMAT_XRGB8888,
            .modifier = mod,
        };
    }
    return true;
}

static bool pick_drm_output(struct drm_backend *drm, int req_w, int req_h, int req_hz) {
    struct swm_server *s = drm->base.server;
    drmModeRes *res = drmModeGetResources(drm->drm_fd);
    if (!res) return false;

    drmModeConnector *chosen = NULL;
    char chosen_name[32] = { 0 };
    int connected_count = 0;

    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *conn = drmModeGetConnectorCurrent(drm->drm_fd, res->connectors[i]);
        if (conn && (conn->connection == DRM_MODE_UNKNOWNCONNECTION ||
                     (conn->connection == DRM_MODE_CONNECTED && conn->count_modes == 0))) {
            drmModeFreeConnector(conn);
            conn = drmModeGetConnector(drm->drm_fd, res->connectors[i]);
        }
        if (!conn) continue;
        if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            char name[32];
            swm_drm_format_connector_name(conn->connector_type, conn->connector_type_id,
                                          name, sizeof(name));
            swm_log(SWM_LOG_INFO, "drm", "detected output %s (%dx%d@%dHz)",
                    name, conn->modes[0].hdisplay, conn->modes[0].vdisplay,
                    conn->modes[0].vrefresh);
            connected_count++;

            bool match = (s->config.output_name &&
                          strcmp(s->config.output_name, name) == 0);
            if (match || (!chosen && !s->config.output_name)) {
                if (chosen) drmModeFreeConnector(chosen);
                chosen = conn;
                snprintf(chosen_name, sizeof(chosen_name), "%s", name);
                if (match) break;
                continue;
            }
        }
        drmModeFreeConnector(conn);
    }

    if (!chosen) {
        if (connected_count == 0) {
            swm_log(SWM_LOG_ERROR, "drm", "no connected display found");
        } else {
            swm_log(SWM_LOG_ERROR, "drm", "requested output '%s' not found",
                    s->config.output_name ? s->config.output_name : "");
        }
        drmModeFreeResources(res);
        return false;
    }

    drm->connector_id = chosen->connector_id;
    snprintf(drm->output_name, sizeof(drm->output_name), "%s", chosen_name);
    const struct swm_output_rule *orule = swm_config_match_output_rule(&s->config, chosen_name);
    if (orule && orule->has_mode) {
        req_w = orule->width;
        req_h = orule->height;
        req_hz = orule->hz;
    }
    if (orule && orule->has_scale) {
        s->config.output_scale = orule->scale;
    }
    drm->mode = select_connector_mode(chosen, req_w, req_h, req_hz);

    uint32_t crtc_id = pick_crtc_for_connector(drm->drm_fd, res, chosen);

    drmModeFreeConnector(chosen);
    drmModeFreeResources(res);

    if (crtc_id == 0) {
        swm_log(SWM_LOG_ERROR, "drm", "no CRTC available for %s", drm->output_name);
        return false;
    }

    drm->crtc_id = crtc_id;
    drm->saved_crtc = drmModeGetCrtc(drm->drm_fd, crtc_id);
    detect_vrr_properties(drm);
    return true;
}

static bool alloc_scanout_buffers(struct drm_backend *drm, struct swm_drm_fb_desc *out_descs,
                                  bool force_linear) {
    drm->gbm = gbm_create_device(drm->drm_fd);
    if (!drm->gbm) {
        swm_log(SWM_LOG_ERROR, "drm", "gbm_create_device failed");
        return false;
    }
    return alloc_scanout_fb_set(drm, drm->mode.hdisplay, drm->mode.vdisplay,
                                drm->scanout_bos, drm->scanout_fbs,
                                drm->scanout_fds, out_descs, force_linear);
}

/* ---------- Backend Ops ---------- */

static void drm_get_size(struct swm_backend *b, int *out_w, int *out_h) {
    struct drm_backend *drm = (struct drm_backend *)b;
    if (out_w) *out_w = (int)drm->mode.hdisplay;
    if (out_h) *out_h = (int)drm->mode.vdisplay;
}

static const char *drm_get_output_name(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    return drm->output_name[0] != '\0' ? drm->output_name : NULL;
}

static bool drm_is_atomic_kms(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    return drm->use_atomic;
}

static void rebind_old_scanout_fbs(struct drm_backend *drm) {
    struct swm_server *s = drm->base.server;
    if (!s || !s->vk || !drm->scanout_bos[0] || drm->scanout_fds[0] < 0) return;
    struct swm_drm_fb_desc old_descs[DRM_FB_COUNT];
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        if (!drm->scanout_bos[i] || drm->scanout_fds[i] < 0) return;
        old_descs[i] = (struct swm_drm_fb_desc){
            .dmabuf_fd = drm->scanout_fds[i],
            .width = drm->mode.hdisplay,
            .height = drm->mode.vdisplay,
            .stride = gbm_bo_get_stride(drm->scanout_bos[i]),
            .offset = gbm_bo_get_offset(drm->scanout_bos[i], 0),
            .drm_format = DRM_FORMAT_XRGB8888,
            .modifier = gbm_bo_get_modifier(drm->scanout_bos[i]),
        };
    }
    swm_vk_rebind_drm_fbs(s->vk, old_descs, DRM_FB_COUNT);
}

static void destroy_extra_output(struct drm_backend *drm, struct drm_extra_output *eo);

static void recompute_extra_out_count(struct drm_backend *drm) {
    int ecnt = 0;
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (drm->extra_outs[e].active) ecnt++;
    }
    drm->extra_out_count = ecnt;
}

static bool drm_switch_output_internal(struct drm_backend *drm, const char *name,
                                       bool probe, bool force_remodeset, bool refresh_heads) {
    struct swm_server *s = drm->base.server;
    if (!drm->seat_active || drm->drm_fd < 0 || !drm->gbm || !s->vk) {
        return false;
    }

    drmModeRes *res = drmModeGetResources(drm->drm_fd);
    if (!res) return false;

    drmModeConnector *conns[16];
    char names[16][32];
    int count = 0;
    int cur_idx = -1;
    int target_idx = -1;

    for (int i = 0; i < res->count_connectors && count < 16; i++) {
        drmModeConnector *c = probe
            ? drmModeGetConnector(drm->drm_fd, res->connectors[i])
            : drmModeGetConnectorCurrent(drm->drm_fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            swm_drm_format_connector_name(c->connector_type, c->connector_type_id,
                                          names[count], sizeof(names[count]));
            if (c->connector_id == drm->connector_id) {
                cur_idx = count;
            }
            if (name && name[0] != '\0' && strcmp(names[count], name) == 0) {
                target_idx = count;
            }
            conns[count++] = c;
        } else {
            drmModeFreeConnector(c);
        }
    }

    if (count == 0) {
        swm_log(SWM_LOG_WARN, "drm", "switch-output: no connected outputs available");
        drmModeFreeResources(res);
        return false;
    }

    if (name && name[0] != '\0') {
        if (target_idx < 0) {
            swm_log(SWM_LOG_WARN, "drm", "switch-output: connector '%s' not connected", name);
            for (int i = 0; i < count; i++) drmModeFreeConnector(conns[i]);
            drmModeFreeResources(res);
            return false;
        }
        if (target_idx == cur_idx && !force_remodeset && !drm->output_disconnected) {
            for (int i = 0; i < count; i++) drmModeFreeConnector(conns[i]);
            drmModeFreeResources(res);
            return true;
        }
    } else {
        if (cur_idx >= 0) {
            if (count < 2) {
                if (!force_remodeset && !drm->output_disconnected) {
                    for (int i = 0; i < count; i++) drmModeFreeConnector(conns[i]);
                    drmModeFreeResources(res);
                    return false;
                }
                target_idx = cur_idx;
            } else {
                target_idx = (cur_idx + 1) % count;
            }
        } else {
            target_idx = 0;
        }
    }

    drmModeConnector *target = conns[target_idx];
    uint32_t new_conn_id = target->connector_id;
    char new_name[32];
    memcpy(new_name, names[target_idx], sizeof(new_name));
    new_name[sizeof(new_name) - 1] = '\0';

    int req_w = 0, req_h = 0, req_hz = 0;
    if (!refresh_heads) {
        /* Honor mode chosen via wlr-output-management-v1 when invoked from drm_apply_output_layout */
        for (int i = 0; i < s->output_head_count; i++) {
            const struct swm_output_head *h = &s->output_heads[i];
            if (h->connector_id == new_conn_id &&
                h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
                req_w = h->modes[h->current_mode_idx].width;
                req_h = h->modes[h->current_mode_idx].height;
                req_hz = h->modes[h->current_mode_idx].refresh_mhz / 1000;
                break;
            }
        }
    } else {
        const struct swm_output_rule *orule = swm_config_match_output_rule(&s->config, new_name);
        if (orule && orule->has_mode) {
            req_w = orule->width;
            req_h = orule->height;
            req_hz = orule->hz;
        }
    }
    drmModeModeInfo new_mode = select_connector_mode(target, req_w, req_h, req_hz);
    /* Exclude CRTCs currently owned by OTHER active secondary outputs */
    uint32_t busy_crtcs[DRM_MAX_EXTRA_OUTPUTS];
    int busy_cnt = 0;
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (drm->extra_outs[e].active &&
            drm->extra_outs[e].connector_id != new_conn_id &&
            drm->extra_outs[e].crtc_id != 0) {
            busy_crtcs[busy_cnt++] = drm->extra_outs[e].crtc_id;
        }
    }
    uint32_t new_crtc_id = pick_crtc_for_connector_excluding(drm->drm_fd, res, target,
                                                             busy_crtcs, busy_cnt);

    for (int i = 0; i < count; i++) drmModeFreeConnector(conns[i]);
    drmModeFreeResources(res);

    if (new_crtc_id == 0) {
        swm_log(SWM_LOG_ERROR, "drm", "switch-output: no CRTC available for %s", new_name);
        return false;
    }

    struct gbm_bo *new_bos[DRM_FB_COUNT];
    uint32_t new_fbs[DRM_FB_COUNT];
    int new_fds[DRM_FB_COUNT];
    struct swm_drm_fb_desc new_descs[DRM_FB_COUNT];
    bool tried_linear = drm->force_linear_scanout || (getenv("WLS_WM_LINEAR_SCANOUT") != NULL);
    if (!alloc_scanout_fb_set(drm, new_mode.hdisplay, new_mode.vdisplay,
                              new_bos, new_fbs, new_fds, new_descs, tried_linear)) {
        return false;
    }

    /* Rebind Vulkan scanout FBs BEFORE touching the active CRTC/cursor */
    bool rebound = swm_vk_rebind_drm_fbs(s->vk, new_descs, DRM_FB_COUNT);
    if (!rebound && !tried_linear) {
        swm_log(SWM_LOG_WARN, "drm",
                "switch-output: tiled scanout Vulkan import failed for %s; retrying linear",
                new_name);
        free_scanout_fb_set(drm->drm_fd, new_bos, new_fbs, new_fds);
        drm->force_linear_scanout = true;
        if (alloc_scanout_fb_set(drm, new_mode.hdisplay, new_mode.vdisplay,
                                 new_bos, new_fbs, new_fds, new_descs, true)) {
            rebound = swm_vk_rebind_drm_fbs(s->vk, new_descs, DRM_FB_COUNT);
        }
    }
    if (!rebound) {
        swm_log(SWM_LOG_ERROR, "drm", "switch-output: swm_vk_rebind_drm_fbs failed for %s", new_name);
        rebind_old_scanout_fbs(drm);
        free_scanout_fb_set(drm->drm_fd, new_bos, new_fbs, new_fds);
        return false;
    }

    /* Release any pending/active direct-scanout client buffers before modeset */
    release_scanout_slot(drm, &drm->scanout_pending, &drm->scanout_active);
    release_scanout_slot(drm, &drm->scanout_active, NULL);

    /* If promoting an active secondary output onto primary, tear down its secondary slot first */
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (drm->extra_outs[e].active &&
            (drm->extra_outs[e].connector_id == new_conn_id ||
             drm->extra_outs[e].crtc_id == new_crtc_id)) {
            destroy_extra_output(drm, &drm->extra_outs[e]);
        }
    }
    recompute_extra_out_count(drm);

    /* Turn off old CRTC if switching to a different CRTC */
    if (drm->crtc_id != 0 && new_crtc_id != drm->crtc_id) {
        if (drm->hw_cursor_ok) {
            drmModeSetCursor(drm->drm_fd, drm->crtc_id, 0, 0, 0);
        }
        if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, 0, 0, 0, NULL, 0, NULL) != 0) {
            swm_log(SWM_LOG_WARN, "drm", "switch-output: failed to disable old CRTC %u: %s",
                    drm->crtc_id, strerror(errno));
        }
    }

    drmModeCrtc *new_saved_crtc = drmModeGetCrtc(drm->drm_fd, new_crtc_id);
    if (drmModeSetCrtc(drm->drm_fd, new_crtc_id, new_fbs[0],
                       0, 0, &new_conn_id, 1, &new_mode) != 0) {
        swm_log(SWM_LOG_ERROR, "drm", "switch-output: drmModeSetCrtc(%s) failed: %s",
                new_name, strerror(errno));
        if (new_saved_crtc) drmModeFreeCrtc(new_saved_crtc);
        /* Roll back Vulkan scanout FBs, old CRTC, and HW cursor before freeing new BOs */
        rebind_old_scanout_fbs(drm);
        if (drm->crtc_id != 0 && drm->scanout_fbs[0] != 0) {
            if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[0],
                               0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "switch-output: rollback drmModeSetCrtc failed: %s",
                        strerror(errno));
            }
            if (drm->hw_cursor_ok && drm->cursor_bo) {
                drm_update_cursor(&drm->base);
            }
        }
        free_scanout_fb_set(drm->drm_fd, new_bos, new_fbs, new_fds);
        return false;
    }

    /* Commit: free old scanout BOs/FBs/fds with zero leaks */
    if (drm->saved_crtc) drmModeFreeCrtc(drm->saved_crtc);
    drm->saved_crtc = new_saved_crtc;
    free_scanout_fb_set(drm->drm_fd, drm->scanout_bos, drm->scanout_fbs, drm->scanout_fds);
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        drm->scanout_bos[i] = new_bos[i];
        drm->scanout_fbs[i] = new_fbs[i];
        drm->scanout_fds[i] = new_fds[i];
    }

    /* Remember current output's scale before switching away */
    if (drm->output_name[0] != '\0') {
        swm_output_scale_remember(s, drm->output_name,
                                  s->layout.scale > 0.0 ? s->layout.scale : 1.0);
    }

    drm->connector_id = new_conn_id;
    drm->crtc_id = new_crtc_id;
    drm->mode = new_mode;
    memcpy(drm->output_name, new_name, sizeof(drm->output_name));
    drm->output_name[sizeof(drm->output_name) - 1] = '\0';
    drm->back_idx = 1;
    if (drm->flip_watchdog) {
        wl_event_source_timer_update(drm->flip_watchdog, 0);
    }
    drm->page_flip_pending = false;
    drm->output_off = false;
    drm->output_disconnected = false;
    drm->base.present_deferred = false;
    s->host_frame_pending = false;

    if (drm->atomic_capable && !drm->use_atomic) {
        drm->use_atomic = true;
        drm->atomic_consecutive_fails = 0;
    }

    drm->vrr_capable = false;
    drm->vrr_prop_id = 0;
    drm->vrr_enabled = false;
    drm->dpms_prop_id = 0;
    detect_vrr_properties(drm);
    detect_atomic_primary_plane(drm);
    if (refresh_heads) {
        refresh_drm_output_heads(drm, false);
    }

    if (drm->mode.vrefresh > 0) {
        s->config.output_hz = (int)drm->mode.vrefresh;
    }

    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    double remembered_sc = 0.0;
    if (swm_output_scale_lookup(s, drm->output_name, &remembered_sc)) {
        sc = remembered_sc;
        s->config.output_scale = sc;
    }
    double new_vw = (double)drm->mode.hdisplay / sc;
    double new_vh = (double)drm->mode.vdisplay / sc;
    if (s->pointer_x > new_vw - 1.0) s->pointer_x = new_vw - 1.0;
    if (s->pointer_y > new_vh - 1.0) s->pointer_y = new_vh - 1.0;
    if (s->pointer_x < 0.0) s->pointer_x = 0.0;
    if (s->pointer_y < 0.0) s->pointer_y = 0.0;

    swm_layout_resize_viewport(&s->layout, new_vw, new_vh, sc);
    if (drm->cursor_bo) {
        uint32_t handle = gbm_bo_get_handle(drm->cursor_bo).u32;
        drm->hw_cursor_ok = (drmModeSetCursor(drm->drm_fd, drm->crtc_id, handle,
                                              SWM_CURSOR_SIZE, SWM_CURSOR_SIZE) == 0);
        if (drm->hw_cursor_ok) {
            drm_update_cursor(&drm->base);
        }
    }
    swm_fractional_scale_notify_all(s);
    swm_output_broadcast_scale(s);
    swm_cursor_on_scale_change(s);
    swm_output_broadcast_mode(s);
    swm_layer_arrange(s);
    swm_lock_surface_reconfigure(s);
    swm_configure_all_views(s);
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);

    swm_log(SWM_LOG_INFO, "drm", "switched output -> %s (%ux%u@%uHz, vrr=%s)",
            drm->output_name, drm->mode.hdisplay, drm->mode.vdisplay, drm->mode.vrefresh,
            drm->vrr_capable ? "capable" : "no");
    return true;
}

static bool drm_switch_output(struct swm_backend *b, const char *name) {
    /* Non-hotplug path: use drmModeGetConnectorCurrent() to avoid blocking EDID probes */
    return drm_switch_output_internal((struct drm_backend *)b, name, false, false, true);
}

static void destroy_extra_output(struct drm_backend *drm, struct drm_extra_output *eo) {
    if (!eo || !eo->active) return;
    if (eo->vk_target_id >= 0 && drm->base.server && drm->base.server->vk) {
        swm_vk_remove_drm_target(drm->base.server->vk, eo->vk_target_id);
    }
    eo->vk_target_id = -1;
    if (drm->drm_fd >= 0) {
        bool crtc_is_primary = (eo->crtc_id != 0 && eo->crtc_id == drm->crtc_id);
        if (!crtc_is_primary && eo->saved_crtc && drm->seat_active) {
            if (drmModeSetCrtc(drm->drm_fd, eo->saved_crtc->crtc_id,
                               eo->saved_crtc->buffer_id,
                               eo->saved_crtc->x, eo->saved_crtc->y,
                               &eo->connector_id, 1, &eo->saved_crtc->mode) != 0) {
                (void)drmModeSetCrtc(drm->drm_fd, eo->crtc_id, 0, 0, 0, NULL, 0, NULL);
            }
        } else if (!crtc_is_primary && drm->seat_active && eo->crtc_id != 0) {
            (void)drmModeSetCrtc(drm->drm_fd, eo->crtc_id, 0, 0, 0, NULL, 0, NULL);
        }
        if (eo->saved_crtc) {
            drmModeFreeCrtc(eo->saved_crtc);
            eo->saved_crtc = NULL;
        }
        free_scanout_fb_set(drm->drm_fd, eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds);
    }
    eo->active = false;
    eo->connector_id = 0;
    eo->crtc_id = 0;
    eo->page_flip_pending = false;
}

static bool init_extra_output(struct drm_backend *drm, int slot,
                              const drmModeRes *res, const drmModeConnector *conn,
                              const char *name, uint32_t crtc_id,
                              int active_ws, double scale,
                              int req_w, int req_h, int req_hz) {
    struct swm_server *s = drm->base.server;
    if (!s || !s->vk) return false;

    struct drm_extra_output *eo = &drm->extra_outs[slot];
    memset(eo, 0, sizeof(*eo));
    eo->vk_target_id = -1;
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) eo->scanout_fds[i] = -1;

    drmModeModeInfo mode = select_connector_mode(conn, req_w, req_h, req_hz);
    struct swm_drm_fb_desc descs[DRM_FB_COUNT];
    bool linear = drm->force_linear_scanout || (getenv("WLS_WM_LINEAR_SCANOUT") != NULL);
    if (!alloc_scanout_fb_set(drm, mode.hdisplay, mode.vdisplay,
                              eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds,
                              descs, linear)) {
        return false;
    }

    eo->vk_target_id = swm_vk_add_drm_target(s->vk, descs, DRM_FB_COUNT);
    if (eo->vk_target_id < 0 && !linear) {
        free_scanout_fb_set(drm->drm_fd, eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds);
        if (alloc_scanout_fb_set(drm, mode.hdisplay, mode.vdisplay,
                                 eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds,
                                 descs, true)) {
            eo->vk_target_id = swm_vk_add_drm_target(s->vk, descs, DRM_FB_COUNT);
        }
    }
    if (eo->vk_target_id < 0) {
        free_scanout_fb_set(drm->drm_fd, eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds);
        return false;
    }

    eo->saved_crtc = drmModeGetCrtc(drm->drm_fd, crtc_id);
    uint32_t conn_id = conn->connector_id;
    if (drmModeSetCrtc(drm->drm_fd, crtc_id, eo->scanout_fbs[0],
                       0, 0, &conn_id, 1, &mode) != 0) {
        swm_log(SWM_LOG_WARN, "drm", "multi-crtc: drmModeSetCrtc(%s) failed: %s",
                name, strerror(errno));
        if (eo->saved_crtc) { drmModeFreeCrtc(eo->saved_crtc); eo->saved_crtc = NULL; }
        swm_vk_remove_drm_target(s->vk, eo->vk_target_id);
        eo->vk_target_id = -1;
        free_scanout_fb_set(drm->drm_fd, eo->scanout_bos, eo->scanout_fbs, eo->scanout_fds);
        return false;
    }

    (void)res;
    eo->active = true;
    eo->connector_id = conn_id;
    eo->crtc_id = crtc_id;
    eo->mode = mode;
    snprintf(eo->name, sizeof(eo->name), "%s", name);
    eo->scale = scale > 0.0 ? scale : 1.0;
    eo->active_workspace = active_ws >= 0 ? active_ws : (slot + 1);
    eo->back_idx = 1;
    eo->page_flip_pending = false;
    eo->flip_ctx.drm = drm;
    eo->flip_ctx.extra_idx = slot;
    swm_log(SWM_LOG_INFO, "drm", "multi-crtc: enabled secondary output %s (%ux%u@%uHz, crtc=%u, ws=%d)",
            eo->name, eo->mode.hdisplay, eo->mode.vdisplay, eo->mode.vrefresh,
            eo->crtc_id, eo->active_workspace);
    return true;
}

static bool drm_apply_output_layout(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    struct swm_server *s = drm->base.server;
    if (!drm->seat_active || drm->drm_fd < 0 || !drm->gbm || !s) return false;

    /* Determine whether primary connector remains enabled (and whether its mode changed) */
    bool primary_wanted = false;
    bool primary_mode_changed = false;
    const char *first_wanted = NULL;
    for (int i = 0; i < s->output_head_count; i++) {
        const struct swm_output_head *h = &s->output_heads[i];
        if (!h->enabled) continue;
        if (!first_wanted) first_wanted = h->name;
        if (h->connector_id == drm->connector_id) {
            primary_wanted = true;
            if (h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
                const struct swm_output_head_mode *hm = &h->modes[h->current_mode_idx];
                int hm_hz = hm->refresh_mhz / 1000;
                if (hm->width != (int32_t)drm->mode.hdisplay ||
                    hm->height != (int32_t)drm->mode.vdisplay ||
                    (hm_hz > 0 && abs(hm_hz - (int)drm->mode.vrefresh) > 1)) {
                    primary_mode_changed = true;
                }
            }
        }
    }
    if (!first_wanted) return false;

    if (!primary_wanted) {
        if (!drm_switch_output_internal(drm, first_wanted, false, false, false)) {
            return false;
        }
    } else if (primary_mode_changed) {
        if (!drm_switch_output_internal(drm, drm->output_name, false, true, false)) {
            return false;
        }
    }

    /* Tear down any secondary outputs that are no longer enabled or whose mode changed */
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (!drm->extra_outs[e].active) continue;
        bool still_enabled = false;
        for (int i = 0; i < s->output_head_count; i++) {
            const struct swm_output_head *h = &s->output_heads[i];
            if (h->enabled &&
                h->connector_id == drm->extra_outs[e].connector_id &&
                drm->extra_outs[e].connector_id != drm->connector_id) {
                bool mode_diff = false;
                if (h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
                    const struct swm_output_head_mode *hm = &h->modes[h->current_mode_idx];
                    int hm_hz = hm->refresh_mhz / 1000;
                    if (hm->width != (int32_t)drm->extra_outs[e].mode.hdisplay ||
                        hm->height != (int32_t)drm->extra_outs[e].mode.vdisplay ||
                        (hm_hz > 0 && abs(hm_hz - (int)drm->extra_outs[e].mode.vrefresh) > 1)) {
                        mode_diff = true;
                    }
                }
                if (!mode_diff) {
                    drm->extra_outs[e].scale = h->scale > 0.0 ? h->scale : 1.0;
                    drm->extra_outs[e].active_workspace = h->active_workspace;
                    still_enabled = true;
                }
                break;
            }
        }
        if (!still_enabled) {
            destroy_extra_output(drm, &drm->extra_outs[e]);
        }
    }

    /* Bring up newly enabled secondary heads on distinct free CRTCs */
    drmModeRes *res = drmModeGetResources(drm->drm_fd);
    if (!res) return false;

    uint32_t used_crtcs[1 + DRM_MAX_EXTRA_OUTPUTS];
    int used_cnt = 0;
    if (drm->crtc_id != 0) used_crtcs[used_cnt++] = drm->crtc_id;
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (drm->extra_outs[e].active && drm->extra_outs[e].crtc_id != 0) {
            used_crtcs[used_cnt++] = drm->extra_outs[e].crtc_id;
        }
    }

    for (int i = 0; i < s->output_head_count; i++) {
        struct swm_output_head *h = &s->output_heads[i];
        if (!h->enabled || h->connector_id == drm->connector_id) continue;

        bool already = false;
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            if (drm->extra_outs[e].active && drm->extra_outs[e].connector_id == h->connector_id) {
                h->crtc_id = drm->extra_outs[e].crtc_id;
                already = true;
                break;
            }
        }
        if (already) continue;

        int slot = -1;
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            if (!drm->extra_outs[e].active) { slot = e; break; }
        }
        if (slot < 0) {
            h->enabled = false;
            h->crtc_id = 0;
            continue;
        }

        drmModeConnector *conn = drmModeGetConnectorCurrent(drm->drm_fd, h->connector_id);
        if (!conn || conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
            if (conn) drmModeFreeConnector(conn);
            h->enabled = false;
            h->crtc_id = 0;
            continue;
        }
        int req_w = 0, req_h = 0, req_hz = 0;
        if (h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
            req_w = h->modes[h->current_mode_idx].width;
            req_h = h->modes[h->current_mode_idx].height;
            req_hz = h->modes[h->current_mode_idx].refresh_mhz / 1000;
        }
        uint32_t crtc_id = pick_crtc_for_connector_excluding(drm->drm_fd, res, conn,
                                                             used_crtcs, used_cnt);
        if (crtc_id != 0 && init_extra_output(drm, slot, res, conn, h->name, crtc_id,
                                              h->active_workspace, h->scale,
                                              req_w, req_h, req_hz)) {
            used_crtcs[used_cnt++] = crtc_id;
            h->crtc_id = crtc_id;
        } else {
            h->enabled = false;
            h->crtc_id = 0;
        }
        drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);

    int ecnt = 0;
    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        if (drm->extra_outs[e].active) ecnt++;
    }
    drm->extra_out_count = ecnt;
    swm_outputs_sync_globals(s);
    swm_layer_arrange(s);
    swm_output_broadcast_mode(s);
    return true;
}

static bool connector_has_mode(const drmModeConnector *conn, const drmModeModeInfo *m) {
    if (!conn || !m) return false;
    for (int i = 0; i < conn->count_modes; i++) {
        if (conn->modes[i].hdisplay == m->hdisplay &&
            conn->modes[i].vdisplay == m->vdisplay &&
            conn->modes[i].vrefresh == m->vrefresh) {
            return true;
        }
    }
    return false;
}

static int on_uevent(int fd, uint32_t mask, void *data) {
    struct drm_backend *drm = data;
    (void)mask;
    bool drm_hotplug = false;
    bool input_need_retry = false;
    char buf[4096];

    for (;;) {
        struct sockaddr_nl src;
        socklen_t src_len = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT,
                             (struct sockaddr *)&src, &src_len);
        if (n <= 0) break;
        if (src_len < sizeof(src) || src.nl_pid != 0) continue;
        buf[n] = '\0';

        bool ev_drm = false;
        enum swm_uevent_input_action input_act = SWM_UEVENT_INPUT_NONE;
        char dev_path[280];
        swm_input_uevent_parse(buf, (size_t)n, &ev_drm, &input_act,
                               dev_path, sizeof(dev_path));
        if (ev_drm) {
            drm_hotplug = true;
        }
        if (drm->li && drm->seat_active && input_act != SWM_UEVENT_INPUT_NONE &&
            dev_path[0] != '\0') {
            bool expect_present = (input_act == SWM_UEVENT_INPUT_ADD ||
                                   input_act == SWM_UEVENT_INPUT_CHANGE);
            if (!reconcile_li_device_path(drm, dev_path, false, expect_present)) {
                input_need_retry = true;
            }
            on_libinput_event(0, 0, drm);
        }
    }

    if (input_need_retry && drm->li && drm->seat_active) {
        schedule_input_rescan(drm, 5);
    }

    if (drm_hotplug && drm->seat_active && drm->drm_fd >= 0 && drm->connector_id != 0) {
        struct swm_server *s = drm->base.server;
        /* Tear down any disconnected secondary CRTC outputs before refreshing head list */
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            struct drm_extra_output *eo = &drm->extra_outs[e];
            if (!eo->active) continue;
            drmModeConnector *ec = drmModeGetConnector(drm->drm_fd, eo->connector_id);
            bool ec_disc = (!ec || ec->connection != DRM_MODE_CONNECTED || ec->count_modes == 0);
            if (ec) drmModeFreeConnector(ec);
            if (ec_disc) {
                swm_log(SWM_LOG_WARN, "drm",
                        "hotplug: secondary output %s disconnected; releasing CRTC %u",
                        eo->name, eo->crtc_id);
                destroy_extra_output(drm, eo);
            }
        }
        recompute_extra_out_count(drm);

        drmModeConnector *cur = drmModeGetConnector(drm->drm_fd, drm->connector_id);
        bool disconnected = (!cur || cur->connection != DRM_MODE_CONNECTED || cur->count_modes == 0);
        if (disconnected) {
            if (cur) drmModeFreeConnector(cur);
            swm_log(SWM_LOG_WARN, "drm", "hotplug: active output %s disconnected, attempting failover",
                    drm->output_name);
            if (!drm_switch_output_internal(drm, NULL, true, false, true)) {
                drm->output_disconnected = true;
                if (drm->flip_watchdog) {
                    wl_event_source_timer_update(drm->flip_watchdog, 0);
                }
                drm->page_flip_pending = false;
                drm->base.present_deferred = true;
                s->host_frame_pending = false;
                refresh_drm_output_heads(drm, false);
                swm_log(SWM_LOG_WARN, "drm",
                        "hotplug: all outputs disconnected; waiting for reconnect");
            }
        } else if (drm->output_disconnected) {
            bool mode_valid = connector_has_mode(cur, &drm->mode);
            drmModeFreeConnector(cur);
            swm_log(SWM_LOG_INFO, "drm",
                    "hotplug: output %s reconnected (mode_valid=%d); restoring CRTC",
                    drm->output_name, mode_valid ? 1 : 0);
            if (!mode_valid) {
                /* Mode changed on reconnected display: perform full remodeset + FB realloc */
                if (!drm_switch_output_internal(drm, drm->output_name, true, true, true)) {
                    (void)drm_switch_output_internal(drm, NULL, true, true, true);
                }
            } else {
                uint32_t front = 1u - drm->back_idx;
                if (drm->dpms_prop_id != 0) {
                    drmModeConnectorSetProperty(drm->drm_fd, drm->connector_id,
                                                drm->dpms_prop_id, DRM_MODE_DPMS_ON);
                }
                if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[front],
                                   0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
                    swm_log(SWM_LOG_WARN, "drm",
                            "hotplug reconnect drmModeSetCrtc(%s) failed (%s); forcing full remodeset",
                            drm->output_name, strerror(errno));
                    (void)drm_switch_output_internal(drm, drm->output_name, true, true, true);
                } else {
                    drm->output_disconnected = false;
                    drm->output_off = false;
                    drm->page_flip_pending = false;
                    drm->base.present_deferred = false;
                    s->host_frame_pending = false;
                    if (drm->atomic_capable && !drm->use_atomic) {
                        drm->use_atomic = true;
                        drm->atomic_consecutive_fails = 0;
                    }
                    detect_vrr_properties(drm);
                    detect_atomic_primary_plane(drm);
                    drm_update_cursor(&drm->base);
                    refresh_drm_output_heads(drm, true);
                    swm_ipc_mark_dirty(s);
                    swm_schedule_redraw(s);
                }
            }
        } else {
            drmModeFreeConnector(cur);
            refresh_drm_output_heads(drm, true);
        }
    }
    return 0;
}

static bool drm_has_hw_cursor(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    return drm->hw_cursor_ok;
}

static void drm_apply_input_config(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    /* Reconfigure existing libinput devices in place without re-adding them (SS2) */
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->li_devs[i].used && drm->li_devs[i].dev) {
            configure_li_device(drm, drm->li_devs[i].dev);
        }
    }
}

static void drm_set_output_power(struct swm_backend *b, bool on) {
    struct drm_backend *drm = (struct drm_backend *)b;
    if (drm->output_off == !on) return;
    drm->output_off = !on;

    if (!drm->seat_active || drm->drm_fd < 0) return;

    if (drm->dpms_prop_id != 0) {
        drmModeConnectorSetProperty(drm->drm_fd, drm->connector_id, drm->dpms_prop_id,
                                    on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF);
    }

    if (!on) {
        if (drm->dpms_prop_id == 0) {
            if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, 0, 0, 0, NULL, 0, NULL) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "output-off drmModeSetCrtc failed: %s", strerror(errno));
            }
        }
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            struct drm_extra_output *eo = &drm->extra_outs[e];
            if (!eo->active || eo->crtc_id == 0) continue;
            if (drmModeSetCrtc(drm->drm_fd, eo->crtc_id, 0, 0, 0, NULL, 0, NULL) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "output-off secondary CRTC %u failed: %s",
                        eo->crtc_id, strerror(errno));
            }
            eo->page_flip_pending = false;
        }
        if (drm->flip_watchdog) {
            wl_event_source_timer_update(drm->flip_watchdog, 0);
        }
        drm->page_flip_pending = false;
        drm->base.present_deferred = true;
        drm->base.server->host_frame_pending = false;
    } else {
        if (drm->dpms_prop_id == 0 && drm->scanout_fbs[0] != 0 && !drm->output_disconnected) {
            uint32_t front = 1u - drm->back_idx;
            if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[front],
                               0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "output-on drmModeSetCrtc failed: %s", strerror(errno));
            }
        }
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            struct drm_extra_output *eo = &drm->extra_outs[e];
            if (!eo->active || eo->crtc_id == 0 || eo->scanout_fbs[0] == 0) continue;
            uint32_t efront = 1u - eo->back_idx;
            if (drmModeSetCrtc(drm->drm_fd, eo->crtc_id, eo->scanout_fbs[efront],
                               0, 0, &eo->connector_id, 1, &eo->mode) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "output-on secondary CRTC %u failed: %s",
                        eo->crtc_id, strerror(errno));
            }
            eo->page_flip_pending = false;
        }
        if (drm->flip_watchdog) {
            wl_event_source_timer_update(drm->flip_watchdog, 0);
        }
        drm->page_flip_pending = false;
        drm->base.present_deferred = false;
        drm->base.server->host_frame_pending = false;
        drm_update_cursor(&drm->base);
        swm_schedule_redraw(drm->base.server);
    }
}

static bool drm_present_frame(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;
    struct swm_server *s = drm->base.server;

    if (!drm->seat_active || drm->output_off || drm->output_disconnected ||
        drm->page_flip_pending || drm->drm_fd < 0) {
        drm->base.present_deferred = true;
        return false;
    }
    drm->base.present_deferred = false;

    struct swm_view *fs = (!s->layout.overview_active)
        ? swm_layout_fullscreen_view(&s->layout) : NULL;
    update_vrr_state(drm, fs != NULL && fs->mapped);

    /* Fast path: bypass Vulkan composition completely for matching fullscreen DMA-BUF
     * (disabled while multi-CRTC secondary outputs or pending screencopy are active). */
    if (drm->extra_out_count == 0 && wl_list_empty(&s->screencopy_pending) &&
        try_direct_scanout(drm)) {
        return true;
    }

    s->direct_scanout_active = false;
    uint32_t idx = drm->back_idx;
    int in_fence_fd = -1;
    bool want_fence = drm->use_atomic && drm->primary_plane_id != 0 &&
                      drm->prop_plane_in_fence_fd != 0;
    if (!swm_vk_render_drm_frame_ex(s->vk, s, idx, want_fence ? &in_fence_fd : NULL)) {
        if (in_fence_fd >= 0) close(in_fence_fd);
        return false;
    }

    int ret = drm_flip_commit(drm, drm->scanout_fbs[idx], in_fence_fd);
    if (ret != 0) {
        if (ret == -EBUSY) {
            if (in_fence_fd >= 0) close(in_fence_fd);
            /* Ensure GPU finishes writing scanout_fbs[idx] before retrying into the same slot */
            swm_vk_wait_last_drm_frame(s->vk);
            return false;
        }
        /* Wait for GPU render completion before synchronous CRTC mode restore */
        wait_sync_file_fd(in_fence_fd);
        if (in_fence_fd >= 0) close(in_fence_fd);
        if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[idx],
                           0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
            swm_log(SWM_LOG_WARN, "drm", "present fallback drmModeSetCrtc failed: %s",
                    strerror(errno));
            return false;
        }
        drm->back_idx = (idx + 1u) % DRM_FB_COUNT;
        release_scanout_slot(drm, &drm->scanout_pending, &drm->scanout_active);
        release_scanout_slot(drm, &drm->scanout_active, NULL);
        drm_update_cursor(&drm->base);
    } else {
        if (in_fence_fd >= 0) close(in_fence_fd);

        drm->back_idx = (idx + 1u) % DRM_FB_COUNT;
        drm->page_flip_pending = true;
        drm->base.present_deferred = true;
        s->host_frame_pending = true;
        if (drm->flip_watchdog) {
            wl_event_source_timer_update(drm->flip_watchdog, 500);
        }
    }

    /* Render & flip any simultaneous active secondary CRTC outputs (shared single VkDevice) */
    if (drm->extra_out_count > 0 && s->vk) {
        for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
            struct drm_extra_output *eo = &drm->extra_outs[e];
            if (!eo->active || eo->page_flip_pending || eo->vk_target_id < 0) continue;
            /* Sync live workspace & scale from server->output_heads[] */
            for (int h = 0; h < s->output_head_count; h++) {
                if (s->output_heads[h].enabled &&
                    s->output_heads[h].connector_id == eo->connector_id) {
                    eo->active_workspace = s->output_heads[h].active_workspace;
                    if (s->output_heads[h].scale > 0.0) {
                        eo->scale = s->output_heads[h].scale;
                    }
                    break;
                }
            }
            uint32_t eidx = eo->back_idx;
            if (swm_vk_render_drm_target(s->vk, s, eo->vk_target_id, eidx,
                                         eo->active_workspace, eo->scale, eo->name)) {
                int eret = drmModePageFlip(drm->drm_fd, eo->crtc_id, eo->scanout_fbs[eidx],
                                           DRM_MODE_PAGE_FLIP_EVENT, &eo->flip_ctx);
                if (eret == 0) {
                    eo->back_idx = (eidx + 1u) % DRM_FB_COUNT;
                    eo->page_flip_pending = true;
                } else if (errno != EBUSY && errno != EAGAIN) {
                    if (drmModeSetCrtc(drm->drm_fd, eo->crtc_id, eo->scanout_fbs[eidx],
                                       0, 0, &eo->connector_id, 1, &eo->mode) == 0) {
                        eo->back_idx = (eidx + 1u) % DRM_FB_COUNT;
                    }
                }
            }
        }
    }
    return true;
}

static void drm_destroy(struct swm_backend *b) {
    struct drm_backend *drm = (struct drm_backend *)b;

    if (drm->base.server) {
        swm_syncobj_set_drm_fd(drm->base.server, -1);
    }
    if (drm->uevent_ev) wl_event_source_remove(drm->uevent_ev);
    if (drm->uevent_fd >= 0) close(drm->uevent_fd);
    if (drm->flip_watchdog) wl_event_source_remove(drm->flip_watchdog);
    if (drm->input_rescan_timer) wl_event_source_remove(drm->input_rescan_timer);
    if (drm->inotify_ev) wl_event_source_remove(drm->inotify_ev);
    if (drm->inotify_fd >= 0) close(drm->inotify_fd);
    if (drm->li_ev) wl_event_source_remove(drm->li_ev);
    for (int i = 0; i < DRM_MAX_SEAT_DEVS; i++) {
        if (drm->li_devs[i].used && drm->li_devs[i].dev) {
            libinput_device_unref(drm->li_devs[i].dev);
            drm->li_devs[i].dev = NULL;
            drm->li_devs[i].used = false;
        }
    }
    if (drm->li) libinput_unref(drm->li);

    release_scanout_slot(drm, &drm->scanout_pending, &drm->scanout_active);
    release_scanout_slot(drm, &drm->scanout_active, NULL);

    for (int e = 0; e < DRM_MAX_EXTRA_OUTPUTS; e++) {
        destroy_extra_output(drm, &drm->extra_outs[e]);
    }
    drm->extra_out_count = 0;

    if (drm->drm_ev) wl_event_source_remove(drm->drm_ev);
    if (drm->drm_fd >= 0) {
        if (drm->hw_cursor_ok) {
            drmModeSetCursor(drm->drm_fd, drm->crtc_id, 0, 0, 0);
        }
        if (drm->saved_crtc && drm->seat_active) {
            if (drmModeSetCrtc(drm->drm_fd, drm->saved_crtc->crtc_id,
                               drm->saved_crtc->buffer_id,
                               drm->saved_crtc->x, drm->saved_crtc->y,
                               &drm->connector_id, 1, &drm->saved_crtc->mode) != 0) {
                swm_log(SWM_LOG_WARN, "drm", "destroy: failed to restore saved CRTC: %s",
                        strerror(errno));
            }
        }
        if (drm->saved_crtc) drmModeFreeCrtc(drm->saved_crtc);

        free_scanout_fb_set(drm->drm_fd, drm->scanout_bos, drm->scanout_fbs, drm->scanout_fds);
        if (drm->cursor_bo) gbm_bo_destroy(drm->cursor_bo);
        if (drm->gbm) gbm_device_destroy(drm->gbm);

        if (drm->seat && drm->drm_dev_id >= 0) {
            libseat_close_device(drm->seat, drm->drm_dev_id);
        }
        close(drm->drm_fd);
    }

    if (drm->seat_ev) wl_event_source_remove(drm->seat_ev);
    if (drm->seat) libseat_close_seat(drm->seat);
    free(drm);
}

static const struct swm_backend_ops drm_ops = {
    .destroy = drm_destroy,
    .get_size = drm_get_size,
    .present_frame = drm_present_frame,
    .has_hw_cursor = drm_has_hw_cursor,
    .update_cursor = drm_update_cursor,
    .apply_input_config = drm_apply_input_config,
    .set_output_power = drm_set_output_power,
    .switch_output = drm_switch_output,
    .get_output_name = drm_get_output_name,
    .is_atomic_kms = drm_is_atomic_kms,
    .apply_output_layout = drm_apply_output_layout,
};

struct swm_backend *swm_backend_drm_create(struct swm_server *s, int width, int height, int hz) {
    struct drm_backend *drm = calloc(1, sizeof(*drm));
    if (!drm) return NULL;

    drm->base.ops = &drm_ops;
    drm->base.server = s;
    drm->base.is_drm = true;
    drm->primary_flip_ctx.drm = drm;
    drm->primary_flip_ctx.extra_idx = -1;
    drm->drm_fd = -1;
    drm->drm_dev_id = -1;
    drm->inotify_fd = -1;
    drm->uevent_fd = -1;
    drm->debug_input = getenv("WLS_WM_DEBUG_INPUT") != NULL ||
                       getenv("SWM_DEBUG_INPUT") != NULL;
    init_scanout_slot(&drm->scanout_active);
    init_scanout_slot(&drm->scanout_pending);
    for (uint32_t i = 0; i < DRM_FB_COUNT; i++) {
        drm->scanout_fds[i] = -1;
    }

    drm->seat = libseat_open_seat(&seat_listener, drm);
    if (!drm->seat) {
        swm_log(SWM_LOG_ERROR, "drm",
                "libseat_open_seat failed (ensure seatd/logind is active on a TTY)");
        free(drm);
        return NULL;
    }

    /* Wait for initial seat enable event */
    for (int tries = 0; tries < 50 && !drm->seat_ready; tries++) {
        if (libseat_dispatch(drm->seat, 100) < 0) break;
    }
    if (!drm->seat_active) {
        swm_log(SWM_LOG_ERROR, "drm", "seat was not enabled");
        drm_destroy(&drm->base);
        return NULL;
    }

    drm->seat_ev = wl_event_loop_add_fd(s->loop, libseat_get_fd(drm->seat),
                                        WL_EVENT_READABLE, on_seat_event, drm);

    /* Probe /dev/dri/card0..3 via libseat */
    for (int card = 0; card < 4; card++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", card);
        int fd = -1;
        int dev_id = libseat_open_device(drm->seat, path, &fd);
        if (dev_id < 0 || fd < 0) continue;
        int fdfl = fcntl(fd, F_GETFD, 0);
        if (fdfl >= 0) fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);

        drm->drm_fd = fd;
        drm->drm_dev_id = dev_id;
        if (pick_drm_output(drm, width, height, hz)) {
            swm_output_scale_remember(s, drm->output_name,
                                      s->config.output_scale > 0.0 ? s->config.output_scale : 1.0);
            swm_log(SWM_LOG_INFO, "drm", "opened %s -> %s (%ux%u@%uHz, vrr=%s)",
                    path, drm->output_name,
                    drm->mode.hdisplay, drm->mode.vdisplay, drm->mode.vrefresh,
                    drm->vrr_capable ? "capable" : "no");
            break;
        }
        libseat_close_device(drm->seat, dev_id);
        close(fd);
        drm->drm_fd = -1;
        drm->drm_dev_id = -1;
    }

    if (drm->drm_fd < 0) {
        swm_log(SWM_LOG_ERROR, "drm", "no usable KMS card with connected output found");
        drm_destroy(&drm->base);
        return NULL;
    }

    struct stat drm_st;
    if (fstat(drm->drm_fd, &drm_st) == 0) {
        swm_dmabuf_set_device(s, (uint64_t)drm_st.st_rdev);
    }
    swm_syncobj_set_drm_fd(s, drm->drm_fd);

    if (getenv("WLS_WM_LEGACY_DRM") == NULL &&
        drmSetClientCap(drm->drm_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0) {
        drm->atomic_capable = true;
        drm->use_atomic = true;
    }
    refresh_drm_output_heads(drm, false);

    struct swm_drm_fb_desc fb_descs[DRM_FB_COUNT];
    bool tried_linear = (getenv("WLS_WM_LINEAR_SCANOUT") != NULL);
    drm->force_linear_scanout = tried_linear;
    if (!alloc_scanout_buffers(drm, fb_descs, tried_linear)) {
        drm_destroy(&drm->base);
        return NULL;
    }

    /* Initialize headless Vulkan targeting the GBM scanout BOs */
    s->vk = swm_vk_create_drm(drm->drm_fd, fb_descs, DRM_FB_COUNT);
    if (!s->vk && !tried_linear) {
        swm_log(SWM_LOG_WARN, "drm", "tiled scanout Vulkan import failed; retrying with linear BOs");
        free_scanout_fb_set(drm->drm_fd, drm->scanout_bos, drm->scanout_fbs, drm->scanout_fds);
        drm->force_linear_scanout = true;
        if (alloc_scanout_fb_set(drm, drm->mode.hdisplay, drm->mode.vdisplay,
                                 drm->scanout_bos, drm->scanout_fbs,
                                 drm->scanout_fds, fb_descs, true)) {
            s->vk = swm_vk_create_drm(drm->drm_fd, fb_descs, DRM_FB_COUNT);
        }
    }
    if (!s->vk) {
        swm_log(SWM_LOG_ERROR, "drm", "failed to initialize headless Vulkan DRM renderer");
        drm_destroy(&drm->base);
        return NULL;
    }
    swm_vk_set_server(s->vk, s);

    /* Update server config refresh rate to actual selected KMS mode */
    if (drm->mode.vrefresh > 0) {
        s->config.output_hz = (int)drm->mode.vrefresh;
    }

    /* Initial modeset onto buffer 0 */
    if (drmModeSetCrtc(drm->drm_fd, drm->crtc_id, drm->scanout_fbs[0],
                       0, 0, &drm->connector_id, 1, &drm->mode) != 0) {
        swm_log(SWM_LOG_ERROR, "drm", "drmModeSetCrtc failed: %s", strerror(errno));
        drm_destroy(&drm->base);
        return NULL;
    }
    detect_atomic_primary_plane(drm);
    drm->back_idx = 1;

    /* Auto-enable connected secondary DRM outputs at startup (up to DRM_MAX_EXTRA_OUTPUTS)
     * unless opted out via WLS_WM_NO_AUTO_MULTI_OUTPUT or per-output output_rule enabled=false. */
    if (getenv("WLS_WM_NO_AUTO_MULTI_OUTPUT") == NULL && s->output_head_count > 1) {
        int enabled_extra = 0;
        int next_ws = 1;
        for (int i = 0; i < s->output_head_count && enabled_extra < DRM_MAX_EXTRA_OUTPUTS; i++) {
            struct swm_output_head *h = &s->output_heads[i];
            if (h->connector_id == drm->connector_id) continue;
            const struct swm_output_rule *orule = swm_config_match_output_rule(&s->config, h->name);
            if (orule && orule->has_enabled && !orule->enabled) continue;
            if (orule && orule->has_scale) {
                h->scale = orule->scale;
                swm_output_scale_remember(s, h->name, orule->scale);
            }
            if (orule && orule->has_mode) {
                for (int m = 0; m < h->mode_count; m++) {
                    int mhz = h->modes[m].refresh_mhz / 1000;
                    if (h->modes[m].width == orule->width && h->modes[m].height == orule->height &&
                        (orule->hz <= 0 || abs(mhz - orule->hz) <= 1)) {
                        h->current_mode_idx = m;
                        break;
                    }
                }
            }
            h->enabled = true;
            h->active_workspace = next_ws++;
            enabled_extra++;
        }
        if (enabled_extra > 0) {
            (void)drm_apply_output_layout(&drm->base);
            swm_output_mgmt_notify_all(s);
        }
    }

    /* Center initial cursor position & upload HW cursor */
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    s->pointer_x = ((double)drm->mode.hdisplay / sc) * 0.5;
    s->pointer_y = ((double)drm->mode.vdisplay / sc) * 0.5;
    setup_hw_cursor(drm);

    drm->drm_ev = wl_event_loop_add_fd(s->loop, drm->drm_fd,
                                       WL_EVENT_READABLE, on_drm_event, drm);
    drm->flip_watchdog = wl_event_loop_add_timer(s->loop, on_flip_watchdog, drm);

    /* Initialize libinput path backend + inotify hotplug */
    drm->li = libinput_path_create_context(&li_iface, drm);
    if (drm->li) {
        scan_input_devices(drm, true);
        libinput_dispatch(drm->li);
        struct libinput_event *init_ev;
        while ((init_ev = libinput_get_event(drm->li)) != NULL) {
            libinput_event_destroy(init_ev);
        }
        drm->li_ev = wl_event_loop_add_fd(s->loop, libinput_get_fd(drm->li),
                                          WL_EVENT_READABLE, on_libinput_event, drm);
    }
    drm->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (drm->inotify_fd >= 0) {
        uint32_t watch_mask = IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB;
        drm->inotify_wd = inotify_add_watch(drm->inotify_fd, "/dev/input", watch_mask);
        if (drm->inotify_wd >= 0) {
            drm->inotify_ev = wl_event_loop_add_fd(s->loop, drm->inotify_fd,
                                                   WL_EVENT_READABLE, on_inotify_event, drm);
        }
    }
    drm->input_rescan_timer = wl_event_loop_add_timer(s->loop, on_input_rescan_timer, drm);

    /* Initialize NETLINK_KOBJECT_UEVENT listener for DRM hotplug failover (0 new deps) */
    drm->uevent_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            NETLINK_KOBJECT_UEVENT);
    if (drm->uevent_fd >= 0) {
        struct sockaddr_nl nl;
        memset(&nl, 0, sizeof(nl));
        nl.nl_family = AF_NETLINK;
        nl.nl_pid = 0;
        nl.nl_groups = 1;
        if (bind(drm->uevent_fd, (struct sockaddr *)&nl, sizeof(nl)) == 0) {
            drm->uevent_ev = wl_event_loop_add_fd(s->loop, drm->uevent_fd,
                                                  WL_EVENT_READABLE, on_uevent, drm);
        } else {
            close(drm->uevent_fd);
            drm->uevent_fd = -1;
        }
    }

    return &drm->base;
}
