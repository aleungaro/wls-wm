#include "server.h"
#include "linux-dmabuf-v1-server-protocol.h"

#include <libdrm/drm_fourcc.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xf86drmMode.h>

static void dmabuf_buffer_destroy_req(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static const struct wl_buffer_interface dmabuf_buffer_impl = {
    .destroy = dmabuf_buffer_destroy_req,
};

static void dmabuf_buffer_resource_destroy(struct wl_resource *res) {
    struct swm_dmabuf *dma = wl_resource_get_user_data(res);
    if (!dma) return;
    if (dma->drm_fb_id != 0 && dma->drm_fd >= 0) {
        if (dma->scanout_refs == 0) {
            drmModeRmFB(dma->drm_fd, dma->drm_fb_id);
        }
        /* When scanout_refs > 0, drm_backend retains fb_id and calls drmModeRmFB on page flip (SS3) */
        dma->drm_fb_id = 0;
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
        for (int i = 0; i < p->dma->n_planes; i++) {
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
    /* Single-plane RGBA/BGRA import only; reject out-of-range planes cleanly */
    if (!p->dma || plane_idx != 0u) {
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
    p->dma->fds[plane_idx] = fd;
    p->dma->offsets[plane_idx] = offset;
    p->dma->strides[plane_idx] = stride;
    p->dma->modifier = ((uint64_t)mod_hi << 32) | (uint64_t)mod_lo;
    p->dma->n_planes = 1;
}

static bool dmabuf_format_supported(uint32_t fmt) {
    return fmt == DRM_FORMAT_ARGB8888 || fmt == DRM_FORMAT_XRGB8888 ||
           fmt == DRM_FORMAT_ABGR8888 || fmt == DRM_FORMAT_XBGR8888;
}

static void free_pending_dma(struct dmabuf_params *p) {
    if (!p || !p->dma) return;
    for (int i = 0; i < p->dma->n_planes; i++) {
        if (p->dma->fds[i] >= 0) close(p->dma->fds[i]);
    }
    free(p->dma);
    p->dma = NULL;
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

    uint64_t span_bytes = (height > 0)
        ? (uint64_t)p->dma->offsets[0] + (uint64_t)p->dma->strides[0] * (uint64_t)height
        : 0;
    bool valid = (p->dma->n_planes == 1 && p->dma->fds[0] >= 0 &&
                  (flags & ~(uint32_t)ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) == 0u &&
                  width > 0 && height > 0 &&
                  width <= SWM_MAX_BUFFER_DIM && height <= SWM_MAX_BUFFER_DIM &&
                  dmabuf_format_supported(format) &&
                  (uint64_t)p->dma->strides[0] >= (uint64_t)width * (uint64_t)4 &&
                  span_bytes <= (256ULL * 1024ULL * 1024ULL));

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
    dma->drm_fd = -1;
    for (int i = 0; i < SWM_MAX_DMABUF_PLANES; i++) {
        dma->fds[i] = -1;
    }
    p->dma = dma;
    wl_resource_set_implementation(pr, &params_impl, p, params_resource_destroy);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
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
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &dmabuf_impl, data, NULL);

    /* Default to DRM_FORMAT_MOD_LINEAR for glitch-free cross-API sampling (no
     * foreign-queue DCC/CCS cache hazards); set SWM_DMABUF_TILED=1 to opt into
     * GPU-native tiled modifiers. */
    bool allow_tiled = getenv("SWM_DMABUF_TILED") != NULL;
    const uint32_t formats[] = {
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ABGR8888,
        DRM_FORMAT_XBGR8888,
    };
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        uint64_t mods[32];
        int n = (allow_tiled && s && s->vk)
            ? swm_vk_get_dmabuf_modifiers(s->vk, formats[i], mods, 32)
            : 0;
        if (n <= 0) {
            send_format_mod(res, v, formats[i], DRM_FORMAT_MOD_LINEAR);
        } else {
            for (int j = 0; j < n; j++) {
                send_format_mod(res, v, formats[i], mods[j]);
            }
        }
    }
}

bool swm_dmabuf_init(struct swm_server *s) {
    s->dmabuf_global = wl_global_create(s->display, &zwp_linux_dmabuf_v1_interface, 3,
                                        s, bind_dmabuf);
    return s->dmabuf_global != NULL;
}
