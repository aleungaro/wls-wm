#define _GNU_SOURCE
#include "server.h"
#include "linux-dmabuf-v1-server-protocol.h"

#include <fcntl.h>
#include <libdrm/drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xf86drmMode.h>

static void dmabuf_buffer_destroy_req(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static const struct wl_buffer_interface dmabuf_buffer_impl = {
    .destroy = dmabuf_buffer_destroy_req,
};

static void dmabuf_unlink(struct swm_dmabuf *dma) {
    if (!dma) return;
    if (dma->link.next != NULL && !wl_list_empty(&dma->link)) {
        wl_list_remove(&dma->link);
        wl_list_init(&dma->link);
    }
}

static void dmabuf_buffer_resource_destroy(struct wl_resource *res) {
    struct swm_dmabuf *dma = wl_resource_get_user_data(res);
    if (!dma) return;
    dmabuf_unlink(dma);
    if (dma->drm_fb_id != 0 && dma->drm_fd >= 0) {
        if (dma->scanout_refs == 0) {
            drmModeRmFB(dma->drm_fd, dma->drm_fb_id);
        }
        /* When scanout_refs > 0, drm_backend retains fb_id and calls drmModeRmFB on page flip (SS3) */
        dma->drm_fb_id = 0;
    }
    if (dma->pending_syncobj_release) {
        /* When scanout_refs > 0, drm_scanout_slot's destroy listener (invoked prior to resource
         * destroy) transfers pending_syncobj_release onto the scanout slot so it signals only on
         * KMS page-flip retirement. Signal here only if no scanout slot claimed ownership. */
        swm_syncobj_release_signal_and_free(dma->pending_syncobj_release);
        dma->pending_syncobj_release = NULL;
    }
    if (dma->vk_tex && dma->server && dma->server->vk) {
        swm_vk_retire_texture(dma->server->vk, dma->vk_tex);
        dma->vk_tex = NULL;
    }
    for (int i = 0; i < dma->n_planes; i++) {
        if (dma->fds[i] >= 0) {
            close(dma->fds[i]);
        }
    }
    free(dma);
}

bool swm_buffer_is_dmabuf(struct wl_resource *buffer_res) {
    return buffer_res &&
           wl_resource_instance_of(buffer_res, &wl_buffer_interface, &dmabuf_buffer_impl);
}

struct swm_dmabuf *swm_dmabuf_from_resource(struct wl_resource *buffer_res) {
    if (!swm_buffer_is_dmabuf(buffer_res)) {
        return NULL;
    }
    return wl_resource_get_user_data(buffer_res);
}

/* ---------- zwp_linux_buffer_params_v1 ---------- */

struct dmabuf_params {
    struct swm_dmabuf *dma;
};

static void params_resource_destroy(struct wl_resource *res) {
    struct dmabuf_params *p = wl_resource_get_user_data(res);
    if (!p) return;
    if (p->dma) {
        dmabuf_unlink(p->dma);
        for (int i = 0; i < SWM_MAX_DMABUF_PLANES; i++) {
            if (p->dma->fds[i] >= 0) close(p->dma->fds[i]);
        }
        free(p->dma);
    }
    free(p);
}

static void params_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void params_add(struct wl_client *client, struct wl_resource *res,
                       int32_t fd, uint32_t plane_idx, uint32_t offset,
                       uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
    struct dmabuf_params *p = wl_resource_get_user_data(res);
    (void)client;
    if (!p || !p->dma) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "dmabuf params already used");
        return;
    }
    if (plane_idx >= SWM_MAX_DMABUF_PLANES) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "invalid plane index %u", plane_idx);
        return;
    }
    if (p->dma->fds[plane_idx] >= 0) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                               "plane %u already set", plane_idx);
        return;
    }
    uint64_t mod = ((uint64_t)mod_hi << 32) | (uint64_t)mod_lo;
    if (p->dma->n_planes > 0 && p->dma->modifier != mod) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                               "mismatched dmabuf plane modifier");
        return;
    }
    p->dma->fds[plane_idx] = fd;
    p->dma->offsets[plane_idx] = offset;
    p->dma->strides[plane_idx] = stride;
    p->dma->modifier = mod;
    if ((int)plane_idx + 1 > p->dma->n_planes) {
        p->dma->n_planes = (int)plane_idx + 1;
    }
}

static bool dmabuf_format_supported(uint32_t fmt) {
    /* Only advertise/accept formats the Vulkan renderer can sample directly.
     * Supports 1-plane linear/tiled RGB and 2..4-plane compressed RGB (Intel CCS / AMD DCC). */
    return fmt == DRM_FORMAT_ARGB8888 || fmt == DRM_FORMAT_XRGB8888 ||
           fmt == DRM_FORMAT_ABGR8888 || fmt == DRM_FORMAT_XBGR8888;
}

static void free_pending_dma(struct dmabuf_params *p) {
    if (!p || !p->dma) return;
    dmabuf_unlink(p->dma);
    for (int i = 0; i < SWM_MAX_DMABUF_PLANES; i++) {
        if (p->dma->fds[i] >= 0) close(p->dma->fds[i]);
    }
    free(p->dma);
    p->dma = NULL;
}

static bool validate_dmabuf_planes(const struct swm_dmabuf *dma, int32_t width,
                                   int32_t height, uint32_t format) {
    (void)format;
    if (!dma || dma->n_planes < 1 || dma->n_planes > SWM_MAX_DMABUF_PLANES) {
        return false;
    }
    /* Ensure all planes 0..n_planes-1 are populated (no gaps) */
    for (int i = 0; i < dma->n_planes; i++) {
        if (dma->fds[i] < 0 || dma->strides[i] == 0) return false;
    }
    /* RGB/BGR (1 plane linear/tiled or 2..4 planes for Intel CCS / AMD DCC compression) */
    uint64_t span0 = (uint64_t)dma->offsets[0] + (uint64_t)dma->strides[0] * (uint64_t)height;
    if ((uint64_t)dma->strides[0] < (uint64_t)width * 4ULL ||
        span0 > (256ULL * 1024ULL * 1024ULL)) {
        return false;
    }
    /* Auxiliary compression metadata planes (planes 1..n_planes-1) must also stay bounded */
    for (int i = 1; i < dma->n_planes; i++) {
        uint64_t span = (uint64_t)dma->offsets[i] + (uint64_t)dma->strides[i] * (uint64_t)height;
        if (span > (256ULL * 1024ULL * 1024ULL)) return false;
    }
    return true;
}

static void create_dmabuf_common(struct wl_client *client, struct wl_resource *params_res,
                                 uint32_t buffer_id, int32_t width, int32_t height,
                                 uint32_t format, uint32_t flags) {
    struct dmabuf_params *p = wl_resource_get_user_data(params_res);
    if (!p->dma) {
        wl_resource_post_error(params_res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "dmabuf params already used");
        return;
    }

    bool valid = ((flags & ~(uint32_t)ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) == 0u &&
                  width > 0 && height > 0 &&
                  width <= SWM_MAX_BUFFER_DIM && height <= SWM_MAX_BUFFER_DIM &&
                  dmabuf_format_supported(format) &&
                  validate_dmabuf_planes(p->dma, width, height, format));

    if (!valid) {
        /* Enforce single-use params semantics even on failed create */
        free_pending_dma(p);
        if (buffer_id == 0) {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        } else {
            wl_resource_post_error(params_res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                   "invalid dmabuf parameters");
        }
        return;
    }

    struct wl_resource *buf_res = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
    if (!buf_res) {
        wl_client_post_no_memory(client);
        return;
    }

    struct swm_dmabuf *dma = p->dma;
    p->dma = NULL; /* Ownership transfers to wl_buffer */
    dma->resource = buf_res;
    dma->width = (uint32_t)width;
    dma->height = (uint32_t)height;
    dma->format = format;
    dma->flags = flags;

    wl_resource_set_implementation(buf_res, &dmabuf_buffer_impl, dma,
                                   dmabuf_buffer_resource_destroy);

    if (buffer_id == 0) {
        zwp_linux_buffer_params_v1_send_created(params_res, buf_res);
    }
}

static void params_create(struct wl_client *c, struct wl_resource *r,
                          int32_t w, int32_t h, uint32_t fmt, uint32_t flags) {
    create_dmabuf_common(c, r, 0, w, h, fmt, flags);
}

static void params_create_immed(struct wl_client *c, struct wl_resource *r,
                                uint32_t buffer_id, int32_t w, int32_t h,
                                uint32_t fmt, uint32_t flags) {
    create_dmabuf_common(c, r, buffer_id, w, h, fmt, flags);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = params_destroy,
    .add = params_add,
    .create = params_create,
    .create_immed = params_create_immed,
};

/* ---------- zwp_linux_dmabuf_v1 ---------- */

static void dmabuf_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void dmabuf_create_params(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    if (s && s->dmabufs.next != NULL) {
        int client_cnt = 0;
        struct swm_dmabuf *it;
        wl_list_for_each(it, &s->dmabufs, link) {
            if (it->client == client) client_cnt++;
        }
        if (client_cnt >= SWM_MAX_DMABUFS_PER_CLIENT) {
            swm_log(SWM_LOG_WARN, "dmabuf",
                    "per-client dmabuf cap (%d) exceeded; rejecting params creation",
                    SWM_MAX_DMABUFS_PER_CLIENT);
            wl_client_post_no_memory(client);
            return;
        }
    }
    struct wl_resource *pr = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                                wl_resource_get_version(res), id);
    if (!pr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct dmabuf_params *p = calloc(1, sizeof(*p));
    struct swm_dmabuf *dma = calloc(1, sizeof(*dma));
    if (!p || !dma) {
        free(p);
        free(dma);
        wl_resource_destroy(pr);
        wl_client_post_no_memory(client);
        return;
    }
    dma->server = s;
    dma->client = client;
    dma->drm_fd = -1;
    wl_list_init(&dma->link);
    if (s && s->dmabufs.next != NULL) {
        wl_list_insert(&s->dmabufs, &dma->link);
    }
    for (int i = 0; i < SWM_MAX_DMABUF_PLANES; i++) {
        dma->fds[i] = -1;
    }
    p->dma = dma;
    wl_resource_set_implementation(pr, &params_impl, p, params_resource_destroy);
}

/* ---------- zwp_linux_dmabuf_feedback_v1 (v4) ---------- */

struct dmabuf_fmt_entry {
    uint32_t format;
    uint32_t pad;
    uint64_t modifier;
};

static dev_t resolve_dmabuf_dev(const struct swm_server *s) {
    if (s && s->drm_dev_id != 0) {
        return (dev_t)s->drm_dev_id;
    }
    struct stat st;
    if (stat("/dev/dri/renderD128", &st) == 0) {
        return st.st_rdev;
    }
    return 0;
}

static size_t collect_dmabuf_entries(struct swm_server *s, struct dmabuf_fmt_entry *out, size_t max_n) {
    bool allow_tiled = getenv("SWM_DMABUF_TILED") != NULL;
    const uint32_t formats[] = {
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ABGR8888,
        DRM_FORMAT_XBGR8888,
    };
    size_t cnt = 0;
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]) && cnt < max_n; i++) {
        uint64_t mods[32];
        int n = (allow_tiled && s && s->vk)
            ? swm_vk_get_dmabuf_modifiers(s->vk, formats[i], mods, 32)
            : 0;
        if (n <= 0) {
            out[cnt++] = (struct dmabuf_fmt_entry){ formats[i], 0, DRM_FORMAT_MOD_LINEAR };
        } else {
            for (int j = 0; j < n && cnt < max_n; j++) {
                out[cnt++] = (struct dmabuf_fmt_entry){ formats[i], 0, mods[j] };
            }
        }
    }
    return cnt;
}

static void feedback_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = feedback_destroy,
};

static bool ensure_dmabuf_fmt_table(struct swm_server *s) {
    if (!s) return false;
    if (s->dmabuf_fmt_fd >= 0 && s->dmabuf_fmt_count > 0) return true;

    struct dmabuf_fmt_entry entries[128];
    size_t n = collect_dmabuf_entries(s, entries, 128);
    if (n == 0) return false;

    size_t table_size = n * sizeof(entries[0]);
    int fd = memfd_create("swm-dmabuf-fmt", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)table_size) < 0) {
        close(fd);
        return false;
    }
    void *map = mmap(NULL, table_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return false;
    }
    memcpy(map, entries, table_size);
    munmap(map, table_size);
    (void)fcntl(fd, F_ADD_SEALS,
                F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);

    s->dmabuf_fmt_fd = fd;
    s->dmabuf_fmt_size = (uint32_t)table_size;
    s->dmabuf_fmt_count = (uint16_t)n;
    return true;
}

static void send_dmabuf_feedback(struct swm_server *s, struct wl_resource *fb_res) {
    if (!ensure_dmabuf_fmt_table(s)) return;

    zwp_linux_dmabuf_feedback_v1_send_format_table(fb_res, s->dmabuf_fmt_fd, s->dmabuf_fmt_size);

    dev_t dev = resolve_dmabuf_dev(s);
    struct wl_array dev_arr;
    wl_array_init(&dev_arr);
    dev_t *dp = wl_array_add(&dev_arr, sizeof(dev_t));
    if (dp) *dp = dev;

    struct wl_array idx_arr;
    wl_array_init(&idx_arr);
    for (uint16_t i = 0; i < s->dmabuf_fmt_count; i++) {
        uint16_t *ip = wl_array_add(&idx_arr, sizeof(uint16_t));
        if (ip) *ip = i;
    }

    zwp_linux_dmabuf_feedback_v1_send_main_device(fb_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb_res, &dev_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb_res, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb_res, &idx_arr);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb_res);
    zwp_linux_dmabuf_feedback_v1_send_done(fb_res);

    wl_array_release(&idx_arr);
    wl_array_release(&dev_arr);
}

static void dmabuf_get_default_feedback(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                                wl_resource_get_version(res), id);
    if (!fb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fb, &feedback_impl, s, NULL);
    send_dmabuf_feedback(s, fb);
}

static void dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, struct wl_resource *surface_res) {
    (void)surface_res;
    dmabuf_get_default_feedback(client, res, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_get_default_feedback,
    .get_surface_feedback = dmabuf_get_surface_feedback,
};

static void send_format_mod(struct wl_resource *res, uint32_t ver,
                            uint32_t fmt, uint64_t mod) {
    zwp_linux_dmabuf_v1_send_format(res, fmt);
    if (ver >= 3) {
        zwp_linux_dmabuf_v1_send_modifier(res, fmt, (uint32_t)(mod >> 32),
                                          (uint32_t)(mod & 0xffffffffu));
    }
}

static void bind_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &dmabuf_impl, data, NULL);

    /* Per zwp_linux_dmabuf_v1 spec, v4+ clients use feedback objects instead of legacy format/modifier */
    if (v >= 4) return;

    struct dmabuf_fmt_entry entries[128];
    size_t n = collect_dmabuf_entries(s, entries, 128);
    for (size_t i = 0; i < n; i++) {
        send_format_mod(res, v, entries[i].format, entries[i].modifier);
    }
}

void swm_dmabuf_set_device(struct swm_server *s, uint64_t dev_id) {
    if (s) s->drm_dev_id = dev_id;
}

void swm_dmabuf_finish(struct swm_server *s) {
    if (!s) return;
    if (s->dmabuf_fmt_fd >= 0) {
        close(s->dmabuf_fmt_fd);
        s->dmabuf_fmt_fd = -1;
    }
    s->dmabuf_fmt_size = 0;
    s->dmabuf_fmt_count = 0;
}

bool swm_dmabuf_init(struct swm_server *s) {
    wl_list_init(&s->dmabufs);
    s->dmabuf_fmt_fd = -1;
    s->dmabuf_fmt_size = 0;
    s->dmabuf_fmt_count = 0;
    s->dmabuf_global = wl_global_create(s->display, &zwp_linux_dmabuf_v1_interface, 4,
                                        s, bind_dmabuf);
    return s->dmabuf_global != NULL;
}
