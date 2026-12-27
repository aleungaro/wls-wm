#define _GNU_SOURCE
#include "server.h"
#include "linux-drm-syncobj-v1-server-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

#define SWM_MAX_SYNCOBJ_TIMELINES 1024

/* ---------- wp_linux_drm_syncobj_timeline_v1 ---------- */

struct swm_syncobj_timeline {
    struct swm_server *server;
    uint32_t handle;
    int refcount;
};

struct swm_syncobj_release {
    struct swm_syncobj_timeline *tl;
    uint64_t point;
};

static struct swm_syncobj_timeline *timeline_ref(struct swm_syncobj_timeline *tl) {
    if (tl) tl->refcount++;
    return tl;
}

static void timeline_unref(struct swm_syncobj_timeline *tl) {
    if (!tl) return;
    tl->refcount--;
    if (tl->refcount > 0) return;
    int drm_fd = tl->server ? tl->server->drm_syncobj_fd : -1;
    if (tl->handle != 0 && drm_fd >= 0) {
        drmSyncobjDestroy(drm_fd, tl->handle);
        tl->handle = 0;
    }
    if (tl->server && tl->server->syncobj_timeline_count > 0) {
        tl->server->syncobj_timeline_count--;
    }
    free(tl);
}

static void timeline_signal(struct swm_syncobj_timeline *tl, uint64_t point) {
    if (!tl || tl->handle == 0 || !tl->server) return;
    int drm_fd = tl->server->drm_syncobj_fd;
    if (drm_fd < 0) return;
    uint32_t h = tl->handle;
    uint64_t pt = point;
    (void)drmSyncobjTimelineSignal(drm_fd, &h, &pt, 1);
}

void swm_syncobj_release_signal_and_free(struct swm_syncobj_release *rel) {
    if (!rel) return;
    if (rel->tl) {
        timeline_signal(rel->tl, rel->point);
        timeline_unref(rel->tl);
    }
    free(rel);
}

static void timeline_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl = {
    .destroy = timeline_destroy_req,
};

static void timeline_resource_destroy(struct wl_resource *res) {
    struct swm_syncobj_timeline *tl = wl_resource_get_user_data(res);
    timeline_unref(tl);
}

/* ---------- wp_linux_drm_syncobj_surface_v1 ---------- */

struct swm_syncobj_surface {
    struct swm_surface *surface;
    struct wl_resource *resource;

    /* Pending (double-buffered, latched on wl_surface.commit) */
    struct swm_syncobj_timeline *pending_acquire_tl;
    uint64_t pending_acquire_pt;
    bool has_pending_acquire;

    struct swm_syncobj_timeline *pending_release_tl;
    uint64_t pending_release_pt;
    bool has_pending_release;

    /* Committed current acquire & release points */
    struct swm_syncobj_timeline *current_acquire_tl;
    uint64_t current_acquire_pt;
    bool has_current_acquire;
    bool current_acquire_waited;

    struct swm_syncobj_timeline *current_release_tl;
    uint64_t current_release_pt;
    bool has_current_release;
};

static void clear_pending_points(struct swm_syncobj_surface *ss) {
    timeline_unref(ss->pending_acquire_tl);
    ss->pending_acquire_tl = NULL;
    ss->pending_acquire_pt = 0;
    ss->has_pending_acquire = false;

    timeline_unref(ss->pending_release_tl);
    ss->pending_release_tl = NULL;
    ss->pending_release_pt = 0;
    ss->has_pending_release = false;
}

static struct swm_syncobj_release *detach_current_release(struct swm_syncobj_surface *ss) {
    struct swm_syncobj_release *rel = NULL;
    if (ss->has_current_release && ss->current_release_tl) {
        rel = calloc(1, sizeof(*rel));
        if (rel) {
            rel->tl = ss->current_release_tl; /* transfer ownership */
            rel->point = ss->current_release_pt;
            ss->current_release_tl = NULL;
        } else {
            /* OOM fallback: signal immediately so client cannot deadlock */
            timeline_signal(ss->current_release_tl, ss->current_release_pt);
            timeline_unref(ss->current_release_tl);
            ss->current_release_tl = NULL;
        }
    } else {
        timeline_unref(ss->current_release_tl);
        ss->current_release_tl = NULL;
    }
    ss->current_release_pt = 0;
    ss->has_current_release = false;

    timeline_unref(ss->current_acquire_tl);
    ss->current_acquire_tl = NULL;
    ss->current_acquire_pt = 0;
    ss->has_current_acquire = false;
    ss->current_acquire_waited = false;
    return rel;
}

static void signal_and_clear_current_points(struct swm_syncobj_surface *ss) {
    struct swm_syncobj_release *rel = detach_current_release(ss);
    swm_syncobj_release_signal_and_free(rel);
}

static void syncobj_surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void syncobj_surface_set_acquire_point(struct wl_client *client, struct wl_resource *res,
                                              struct wl_resource *timeline_res,
                                              uint32_t point_hi, uint32_t point_lo) {
    (void)client;
    struct swm_syncobj_surface *ss = wl_resource_get_user_data(res);
    if (!ss || !ss->surface) {
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
                               "associated wl_surface was destroyed");
        return;
    }
    struct swm_syncobj_timeline *tl = wl_resource_get_user_data(timeline_res);
    timeline_unref(ss->pending_acquire_tl);
    ss->pending_acquire_tl = timeline_ref(tl);
    ss->pending_acquire_pt = ((uint64_t)point_hi << 32) | (uint64_t)point_lo;
    ss->has_pending_acquire = true;
}

static void syncobj_surface_set_release_point(struct wl_client *client, struct wl_resource *res,
                                              struct wl_resource *timeline_res,
                                              uint32_t point_hi, uint32_t point_lo) {
    (void)client;
    struct swm_syncobj_surface *ss = wl_resource_get_user_data(res);
    if (!ss || !ss->surface) {
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
                               "associated wl_surface was destroyed");
        return;
    }
    struct swm_syncobj_timeline *tl = wl_resource_get_user_data(timeline_res);
    timeline_unref(ss->pending_release_tl);
    ss->pending_release_tl = timeline_ref(tl);
    ss->pending_release_pt = ((uint64_t)point_hi << 32) | (uint64_t)point_lo;
    ss->has_pending_release = true;
}

static const struct wp_linux_drm_syncobj_surface_v1_interface syncobj_surface_impl = {
    .destroy = syncobj_surface_destroy_req,
    .set_acquire_point = syncobj_surface_set_acquire_point,
    .set_release_point = syncobj_surface_set_release_point,
};

static void syncobj_surface_resource_destroy(struct wl_resource *res) {
    struct swm_syncobj_surface *ss = wl_resource_get_user_data(res);
    if (!ss) return;
    if (ss->surface && ss->surface->syncobj == ss) {
        ss->surface->syncobj = NULL;
    }
    clear_pending_points(ss);
    signal_and_clear_current_points(ss);
    free(ss);
}

bool swm_syncobj_surface_commit(struct swm_surface *surf, bool buffer_attached,
                                bool has_buffer, bool is_dmabuf,
                                struct swm_syncobj_release **out_prev_release) {
    if (out_prev_release) *out_prev_release = NULL;
    if (!surf || !surf->syncobj) return true;
    struct swm_syncobj_surface *ss = surf->syncobj;
    bool has_acq = ss->has_pending_acquire;
    bool has_rel = ss->has_pending_release;

    if (!buffer_attached || !has_buffer) {
        if (has_acq || has_rel) {
            clear_pending_points(ss);
            wl_resource_post_error(ss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
                                   "syncobj point set without non-null buffer");
            return false;
        }
        if (buffer_attached && !has_buffer) {
            struct swm_syncobj_release *prev = detach_current_release(ss);
            if (out_prev_release) *out_prev_release = prev;
            else swm_syncobj_release_signal_and_free(prev);
        }
        return true;
    }

    if (!is_dmabuf) {
        clear_pending_points(ss);
        wl_resource_post_error(ss->resource,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
                               "explicit sync requires a linux-dmabuf buffer");
        return false;
    }
    if (!has_acq) {
        clear_pending_points(ss);
        wl_resource_post_error(ss->resource,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                               "no acquire point set for explicit sync commit");
        return false;
    }
    if (!has_rel) {
        clear_pending_points(ss);
        wl_resource_post_error(ss->resource,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
                               "no release point set for explicit sync commit");
        return false;
    }
    if (ss->pending_acquire_tl == ss->pending_release_tl &&
        ss->pending_acquire_pt >= ss->pending_release_pt) {
        clear_pending_points(ss);
        wl_resource_post_error(ss->resource,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
                               "acquire point must be strictly less than release point on same timeline");
        return false;
    }

    /* Detach previous committed release point so caller defers signaling until GPU/KMS finishes */
    struct swm_syncobj_release *prev = detach_current_release(ss);
    if (out_prev_release) *out_prev_release = prev;
    else swm_syncobj_release_signal_and_free(prev);

    ss->current_acquire_tl = ss->pending_acquire_tl;
    ss->current_acquire_pt = ss->pending_acquire_pt;
    ss->has_current_acquire = true;
    ss->current_acquire_waited = false;
    ss->pending_acquire_tl = NULL;
    ss->pending_acquire_pt = 0;
    ss->has_pending_acquire = false;

    ss->current_release_tl = ss->pending_release_tl;
    ss->current_release_pt = ss->pending_release_pt;
    ss->has_current_release = true;
    ss->pending_release_tl = NULL;
    ss->pending_release_pt = 0;
    ss->has_pending_release = false;
    return true;
}

bool swm_syncobj_surface_wait_acquire(struct swm_surface *surf, uint64_t timeout_ns) {
    if (!surf || !surf->syncobj) return true;
    struct swm_syncobj_surface *ss = surf->syncobj;
    if (!ss->has_current_acquire || ss->current_acquire_waited) return true;
    struct swm_syncobj_timeline *tl = ss->current_acquire_tl;
    if (!tl || tl->handle == 0 || !tl->server || tl->server->drm_syncobj_fd < 0) {
        ss->current_acquire_waited = true;
        return true;
    }
    int drm_fd = tl->server->drm_syncobj_fd;
    uint32_t handle = tl->handle;
    uint64_t point = ss->current_acquire_pt;
    /* timeout_ns == 0 performs an immediate non-blocking poll (DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT). */
    int64_t abs_timeout = (timeout_ns == 0ULL) ? 0 : (int64_t)(swm_now_ns() + timeout_ns);
    unsigned int flags = (timeout_ns == 0ULL) ? 0u : DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    int ret = drmSyncobjTimelineWait(drm_fd, &handle, &point, 1, abs_timeout, flags, NULL);
    if (ret == 0) {
        ss->current_acquire_waited = true;
        return true;
    }
    return false;
}

void swm_syncobj_surface_signal_release(struct swm_surface *surf) {
    if (!surf || !surf->syncobj) return;
    signal_and_clear_current_points(surf->syncobj);
}

void swm_syncobj_surface_on_wl_destroy(struct swm_surface *surf) {
    if (!surf || !surf->syncobj) return;
    struct swm_syncobj_surface *ss = surf->syncobj;
    clear_pending_points(ss);
    signal_and_clear_current_points(ss);
    ss->surface = NULL;
    surf->syncobj = NULL;
}

/* ---------- wp_linux_drm_syncobj_manager_v1 ---------- */

static void manager_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void manager_get_surface(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface_res) {
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!surf) return;
    if (surf->syncobj) {
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "wl_surface already has a syncobj surface");
        return;
    }
    struct wl_resource *sr = wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface,
                                                wl_resource_get_version(res), id);
    if (!sr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_syncobj_surface *ss = calloc(1, sizeof(*ss));
    if (!ss) {
        wl_resource_destroy(sr);
        wl_client_post_no_memory(client);
        return;
    }
    ss->surface = surf;
    ss->resource = sr;
    surf->syncobj = ss;
    wl_resource_set_implementation(sr, &syncobj_surface_impl, ss, syncobj_surface_resource_destroy);
}

static void manager_import_timeline(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, int32_t fd) {
    struct swm_server *s = wl_resource_get_user_data(res);
    if (fd < 0 || fcntl(fd, F_GETFD) < 0) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                               "invalid syncobj file descriptor");
        return;
    }
    if (!s || s->syncobj_timeline_count >= SWM_MAX_SYNCOBJ_TIMELINES) {
        close(fd);
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                               "syncobj timeline limit exceeded");
        return;
    }

    uint32_t handle = 0;
    int drm_fd = s->drm_syncobj_fd;
    if (!s->syncobj_mock_mode) {
        if (drm_fd < 0 || drmSyncobjFDToHandle(drm_fd, fd, &handle) != 0) {
            close(fd);
            wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                                   "drmSyncobjFDToHandle failed");
            return;
        }
    }
    /* Close the imported fd immediately after converting to a DRM syncobj handle (zero FD hoarding) */
    close(fd);

    struct wl_resource *tr = wl_resource_create(client, &wp_linux_drm_syncobj_timeline_v1_interface,
                                                wl_resource_get_version(res), id);
    if (!tr) {
        if (handle != 0 && drm_fd >= 0) drmSyncobjDestroy(drm_fd, handle);
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_syncobj_timeline *tl = calloc(1, sizeof(*tl));
    if (!tl) {
        if (handle != 0 && drm_fd >= 0) drmSyncobjDestroy(drm_fd, handle);
        wl_resource_destroy(tr);
        wl_client_post_no_memory(client);
        return;
    }
    tl->server = s;
    tl->handle = handle;
    tl->refcount = 1;
    s->syncobj_timeline_count++;
    wl_resource_set_implementation(tr, &timeline_impl, tl, timeline_resource_destroy);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl = {
    .destroy = manager_destroy,
    .get_surface = manager_get_surface,
    .import_timeline = manager_import_timeline,
};

static void bind_syncobj_manager(struct wl_client *client, void *data,
                                 uint32_t version, uint32_t id) {
    uint32_t v = version < 1 ? version : 1;
    struct wl_resource *res = wl_resource_create(client, &wp_linux_drm_syncobj_manager_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &manager_impl, data, NULL);
}

void swm_syncobj_set_drm_fd(struct swm_server *s, int drm_fd) {
    if (!s) return;
    s->drm_syncobj_fd = drm_fd;
    if (drm_fd >= 0 && !s->syncobj_global && s->display) {
        uint64_t cap = 0;
        if (drmGetCap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap != 0) {
            s->syncobj_global = wl_global_create(
                s->display, &wp_linux_drm_syncobj_manager_v1_interface,
                1, s, bind_syncobj_manager);
        }
    }
}

bool swm_syncobj_init(struct swm_server *s) {
    if (!s || !s->display) return false;
    s->drm_syncobj_fd = -1;
    s->syncobj_timeline_count = 0;
    s->syncobj_mock_mode = false;
    /* Global is advertised only once a timeline-capable DRM fd is attached via swm_syncobj_set_drm_fd */
    return true;
}

bool swm_syncobj_init_mock(struct swm_server *s) {
    if (!s || !s->display) return false;
    s->drm_syncobj_fd = -1;
    s->syncobj_timeline_count = 0;
    s->syncobj_mock_mode = true;
    if (!s->syncobj_global) {
        s->syncobj_global = wl_global_create(
            s->display, &wp_linux_drm_syncobj_manager_v1_interface,
            1, s, bind_syncobj_manager);
    }
    return s->syncobj_global != NULL;
}
