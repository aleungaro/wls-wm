#include "server.h"
#include "wlr-screencopy-unstable-v1-server-protocol.h"

#include <math.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-server-protocol.h>

struct swm_screencopy_frame {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link; /* server->screencopy_pending (when pending) */
    struct wl_resource *buffer_res;
    struct wl_listener buffer_destroy;
    uint32_t x, y, w, h;
    bool overlay_cursor;
    bool used;
    bool failed;
    bool pending;
    bool with_damage;
};

void swm_screencopy_blend_cursor(uint32_t *dst_pixels, uint32_t dst_stride_bytes,
                                 uint32_t cap_x, uint32_t cap_y,
                                 uint32_t cap_w, uint32_t cap_h,
                                 const uint32_t *cursor_pixels,
                                 int32_t cur_x, int32_t cur_y) {
    if (!dst_pixels || !cursor_pixels || cap_w == 0 || cap_h == 0) return;
    if ((dst_stride_bytes & 3u) != 0u || (uint64_t)dst_stride_bytes < (uint64_t)cap_w * 4ULL) return;

    int64_t rel_x = (int64_t)cur_x - (int64_t)cap_x;
    int64_t rel_y = (int64_t)cur_y - (int64_t)cap_y;

    int64_t cy_start = rel_y < 0 ? -rel_y : 0;
    int64_t cx_start = rel_x < 0 ? -rel_x : 0;
    int64_t cy_end = SWM_CURSOR_SIZE;
    int64_t cx_end = SWM_CURSOR_SIZE;
    if (rel_y + cy_end > (int64_t)cap_h) cy_end = (int64_t)cap_h - rel_y;
    if (rel_x + cx_end > (int64_t)cap_w) cx_end = (int64_t)cap_w - rel_x;
    if (cy_start >= cy_end || cx_start >= cx_end) return;

    uint8_t *dst_base = (uint8_t *)dst_pixels;
    for (int64_t cy = cy_start; cy < cy_end; cy++) {
        uint32_t *dst_row = (uint32_t *)(dst_base + (size_t)(rel_y + cy) * dst_stride_bytes);
        const uint32_t *src_row = cursor_pixels + (size_t)cy * SWM_CURSOR_SIZE;
        for (int64_t cx = cx_start; cx < cx_end; cx++) {
            uint32_t sp = src_row[cx];
            uint32_t sa = (sp >> 24) & 0xFFu;
            if (sa == 0u) continue;
            if (sa == 255u) {
                dst_row[rel_x + cx] = sp;
                continue;
            }
            uint32_t dp = dst_row[rel_x + cx];
            uint32_t inv_a = 255u - sa;
            uint32_t sr = (sp >> 16) & 0xFFu;
            uint32_t sg = (sp >> 8) & 0xFFu;
            uint32_t sb = sp & 0xFFu;
            uint32_t dr = (dp >> 16) & 0xFFu;
            uint32_t dg = (dp >> 8) & 0xFFu;
            uint32_t db = dp & 0xFFu;
            uint32_t or_ = sr + ((dr * inv_a + 127u) / 255u);
            uint32_t og  = sg + ((dg * inv_a + 127u) / 255u);
            uint32_t ob  = sb + ((db * inv_a + 127u) / 255u);
            if (or_ > 255u) or_ = 255u;
            if (og > 255u)  og  = 255u;
            if (ob > 255u)  ob  = 255u;
            dst_row[rel_x + cx] = 0xFF000000u | (or_ << 16) | (og << 8) | ob;
        }
    }
}

bool swm_screencopy_clamp_region(int32_t req_x, int32_t req_y, int32_t req_w, int32_t req_h,
                                 double scale, uint32_t out_w, uint32_t out_h,
                                 uint32_t *dst_x, uint32_t *dst_y,
                                 uint32_t *dst_w, uint32_t *dst_h) {
    if (req_w <= 0 || req_h <= 0 || out_w == 0 || out_h == 0 || !(scale > 0.0) ||
        !dst_x || !dst_y || !dst_w || !dst_h) {
        return false;
    }
    double sx1 = (double)req_x * scale;
    double sy1 = (double)req_y * scale;
    double sx2 = ((double)req_x + (double)req_w) * scale;
    double sy2 = ((double)req_y + (double)req_h) * scale;

    int64_t x1 = (int64_t)llround(sx1);
    int64_t y1 = (int64_t)llround(sy1);
    int64_t x2 = (int64_t)llround(sx2);
    int64_t y2 = (int64_t)llround(sy2);

    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > (int64_t)out_w) x2 = (int64_t)out_w;
    if (y2 > (int64_t)out_h) y2 = (int64_t)out_h;

    if (x2 <= x1 || y2 <= y1) return false;
    int64_t cw = x2 - x1;
    int64_t ch = y2 - y1;
    if (cw > SWM_MAX_BUFFER_DIM || ch > SWM_MAX_BUFFER_DIM) return false;

    *dst_x = (uint32_t)x1;
    *dst_y = (uint32_t)y1;
    *dst_w = (uint32_t)cw;
    *dst_h = (uint32_t)ch;
    return true;
}

bool swm_screencopy_validate_buffer(uint32_t fmt, int32_t w, int32_t h, int32_t stride,
                                    uint32_t expected_w, uint32_t expected_h) {
    if (fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888) {
        return false;
    }
    if (expected_w == 0 || expected_h == 0 ||
        expected_w > SWM_MAX_BUFFER_DIM || expected_h > SWM_MAX_BUFFER_DIM) {
        return false;
    }
    if (w <= 0 || h <= 0 || (uint32_t)w != expected_w || (uint32_t)h != expected_h) {
        return false;
    }
    if (stride <= 0 || (stride & 3) != 0 || (uint64_t)stride < (uint64_t)expected_w * 4ULL) {
        return false;
    }
    return true;
}

static bool screencopy_output_dims(const struct swm_server *s, uint32_t *out_w, uint32_t *out_h) {
    if (!s || !out_w || !out_h) return false;
    if (s->vk && swm_vk_get_extent(s->vk, out_w, out_h) && *out_w > 0 && *out_h > 0) {
        return *out_w <= SWM_MAX_BUFFER_DIM && *out_h <= SWM_MAX_BUFFER_DIM;
    }
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int64_t pw = (int64_t)llround(s->layout.viewport_w * sc);
    int64_t ph = (int64_t)llround(s->layout.viewport_h * sc);
    if (pw <= 0 || ph <= 0 || pw > SWM_MAX_BUFFER_DIM || ph > SWM_MAX_BUFFER_DIM) {
        return false;
    }
    *out_w = (uint32_t)pw;
    *out_h = (uint32_t)ph;
    return true;
}

static void screencopy_detach_pending(struct swm_screencopy_frame *f) {
    if (!f) return;
    if (f->buffer_res) {
        wl_list_remove(&f->buffer_destroy.link);
        wl_list_init(&f->buffer_destroy.link);
        f->buffer_res = NULL;
    }
    if (f->pending) {
        wl_list_remove(&f->link);
        wl_list_init(&f->link);
        f->pending = false;
    }
}

static void on_screencopy_buffer_destroy(struct wl_listener *listener, void *data) {
    struct swm_screencopy_frame *f = wl_container_of(listener, f, buffer_destroy);
    (void)data;
    screencopy_detach_pending(f);
    if (!f->failed && f->resource) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(f->resource);
    }
}

static void screencopy_frame_resource_destroy(struct wl_resource *res) {
    struct swm_screencopy_frame *f = wl_resource_get_user_data(res);
    if (!f) return;
    screencopy_detach_pending(f);
    free(f);
}

static void screencopy_complete_frame(struct swm_screencopy_frame *f,
                                      struct wl_resource *buffer_res,
                                      bool with_damage) {
    if (!f || !f->server || !f->resource) return;
    struct swm_server *s = f->server;

    if (s->session_lock_active || !s->vk || !buffer_res) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(f->resource);
        return;
    }

    struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer_res);
    if (!shm) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(f->resource);
        return;
    }

    uint32_t fmt = wl_shm_buffer_get_format(shm);
    int32_t bw = wl_shm_buffer_get_width(shm);
    int32_t bh = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    if (!swm_screencopy_validate_buffer(fmt, bw, bh, stride, f->w, f->h)) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(f->resource);
        return;
    }

    wl_shm_buffer_begin_access(shm);
    void *pixels = wl_shm_buffer_get_data(shm);
    bool ok = pixels != NULL &&
              swm_vk_readback_region(s->vk, f->x, f->y, f->w, f->h,
                                     pixels, (uint32_t)stride);
    if (ok && f->overlay_cursor && s->cursor_mode != SWM_CURSOR_HIDDEN) {
        double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
        int32_t cur_x = (int32_t)llround(s->pointer_x * sc) - s->cursor_phys_hot_x;
        int32_t cur_y = (int32_t)llround(s->pointer_y * sc) - s->cursor_phys_hot_y;
        swm_screencopy_blend_cursor((uint32_t *)pixels, (uint32_t)stride,
                                    f->x, f->y, f->w, f->h,
                                    s->cursor_pixels, cur_x, cur_y);
    }
    wl_shm_buffer_end_access(shm);

    if (!ok) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(f->resource);
        return;
    }

    if (with_damage && wl_resource_get_version(f->resource) >= 2) {
        zwlr_screencopy_frame_v1_send_damage(f->resource, 0, 0, f->w, f->h);
    }
    zwlr_screencopy_frame_v1_send_flags(f->resource, 0);

    struct timespec ts = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t sec = ts.tv_sec >= 0 ? (uint64_t)ts.tv_sec : 0ULL;
    uint32_t sec_hi = (uint32_t)(sec >> 32);
    uint32_t sec_lo = (uint32_t)(sec & 0xFFFFFFFFu);
    uint32_t nsec = ts.tv_nsec >= 0 ? (uint32_t)ts.tv_nsec : 0u;
    zwlr_screencopy_frame_v1_send_ready(f->resource, sec_hi, sec_lo, nsec);
}

void swm_screencopy_flush_pending(struct swm_server *s) {
    if (!s || wl_list_empty(&s->screencopy_pending)) return;
    struct swm_screencopy_frame *f, *tmp;
    wl_list_for_each_safe(f, tmp, &s->screencopy_pending, link) {
        struct wl_resource *buf_res = f->buffer_res;
        bool with_dmg = f->with_damage;
        screencopy_detach_pending(f);
        screencopy_complete_frame(f, buf_res, with_dmg);
    }
}

void swm_screencopy_fail_all(struct swm_server *s) {
    if (!s || wl_list_empty(&s->screencopy_pending)) return;
    struct swm_screencopy_frame *f, *tmp;
    wl_list_for_each_safe(f, tmp, &s->screencopy_pending, link) {
        screencopy_detach_pending(f);
        if (!f->failed && f->resource) {
            f->failed = true;
            zwlr_screencopy_frame_v1_send_failed(f->resource);
        }
    }
}

bool swm_screencopy_can_queue(const struct swm_server *s) {
    if (!s) return false;
    return wl_list_length(&s->screencopy_pending) < SWM_MAX_SCREENCOPY_PENDING;
}

static void screencopy_frame_do_copy(struct wl_resource *frame_res,
                                     struct wl_resource *buffer_res,
                                     bool with_damage) {
    struct swm_screencopy_frame *f = wl_resource_get_user_data(frame_res);
    if (!f || !f->server) return;

    if (f->used) {
        wl_resource_post_error(frame_res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED,
                               "screencopy frame already used");
        return;
    }
    f->used = true;

    if (f->failed) {
        return;
    }
    if (f->server->session_lock_active) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(frame_res);
        return;
    }

    struct wl_shm_buffer *shm = buffer_res ? wl_shm_buffer_get(buffer_res) : NULL;
    if (!shm) {
        wl_resource_post_error(frame_res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
                               "screencopy buffer is not wl_shm");
        return;
    }

    uint32_t fmt = wl_shm_buffer_get_format(shm);
    int32_t bw = wl_shm_buffer_get_width(shm);
    int32_t bh = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    if (!swm_screencopy_validate_buffer(fmt, bw, bh, stride, f->w, f->h)) {
        wl_resource_post_error(frame_res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
                               "invalid screencopy buffer format, dimensions, or stride");
        return;
    }

    if (!f->server->vk) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(frame_res);
        return;
    }

    if (with_damage || f->server->direct_scanout_active) {
        if (!swm_screencopy_can_queue(f->server)) {
            f->failed = true;
            zwlr_screencopy_frame_v1_send_failed(frame_res);
            return;
        }
        /* Damage-paced capture (or direct-scanout active where compositor scanout FB would be stale):
         * wait for the next Vulkan-composited frame in render_and_pace(). */
        f->buffer_res = buffer_res;
        f->buffer_destroy.notify = on_screencopy_buffer_destroy;
        wl_resource_add_destroy_listener(buffer_res, &f->buffer_destroy);
        f->with_damage = with_damage;
        f->pending = true;
        wl_list_insert(f->server->screencopy_pending.prev, &f->link);
        if (!with_damage) {
            swm_schedule_redraw(f->server);
        }
        return;
    }

    screencopy_complete_frame(f, buffer_res, false);
}

static void screencopy_frame_copy(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *buffer) {
    (void)client;
    screencopy_frame_do_copy(res, buffer, false);
}

static void screencopy_frame_copy_with_damage(struct wl_client *client, struct wl_resource *res,
                                              struct wl_resource *buffer) {
    (void)client;
    screencopy_frame_do_copy(res, buffer, true);
}

static void screencopy_frame_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl = {
    .copy = screencopy_frame_copy,
    .destroy = screencopy_frame_destroy,
    .copy_with_damage = screencopy_frame_copy_with_damage,
};

static void screencopy_create_frame(struct wl_client *client, struct wl_resource *mgr_res,
                                    uint32_t id, int32_t overlay_cursor,
                                    bool has_region, int32_t rx, int32_t ry,
                                    int32_t rw, int32_t rh) {
    struct swm_server *s = wl_resource_get_user_data(mgr_res);
    int ver = wl_resource_get_version(mgr_res);
    struct wl_resource *fr = wl_resource_create(client, &zwlr_screencopy_frame_v1_interface, ver, id);
    if (!fr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_screencopy_frame *f = calloc(1, sizeof(*f));
    if (!f) {
        wl_resource_destroy(fr);
        wl_client_post_no_memory(client);
        return;
    }
    f->server = s;
    f->resource = fr;
    f->overlay_cursor = (overlay_cursor != 0);
    wl_list_init(&f->link);
    wl_list_init(&f->buffer_destroy.link);
    wl_resource_set_implementation(fr, &screencopy_frame_impl, f, screencopy_frame_resource_destroy);

    uint32_t out_w = 0, out_h = 0;
    if (!s || s->session_lock_active || !screencopy_output_dims(s, &out_w, &out_h)) {
        f->failed = true;
        zwlr_screencopy_frame_v1_send_failed(fr);
        return;
    }

    uint32_t fx = 0, fy = 0, fw = out_w, fh = out_h;
    if (has_region) {
        double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
        if (!swm_screencopy_clamp_region(rx, ry, rw, rh, sc, out_w, out_h, &fx, &fy, &fw, &fh)) {
            f->failed = true;
            zwlr_screencopy_frame_v1_send_failed(fr);
            return;
        }
    }
    f->x = fx;
    f->y = fy;
    f->w = fw;
    f->h = fh;

    zwlr_screencopy_frame_v1_send_buffer(fr, WL_SHM_FORMAT_XRGB8888, fw, fh, fw * 4u);
    if (ver >= 3) {
        zwlr_screencopy_frame_v1_send_buffer_done(fr);
    }
}

static void screencopy_mgr_capture_output(struct wl_client *client, struct wl_resource *res,
                                          uint32_t frame, int32_t overlay_cursor,
                                          struct wl_resource *output) {
    (void)output;
    screencopy_create_frame(client, res, frame, overlay_cursor, false, 0, 0, 0, 0);
}

static void screencopy_mgr_capture_output_region(struct wl_client *client, struct wl_resource *res,
                                                 uint32_t frame, int32_t overlay_cursor,
                                                 struct wl_resource *output,
                                                 int32_t x, int32_t y,
                                                 int32_t width, int32_t height) {
    (void)output;
    screencopy_create_frame(client, res, frame, overlay_cursor, true, x, y, width, height);
}

static void screencopy_mgr_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwlr_screencopy_manager_v1_interface screencopy_mgr_impl = {
    .capture_output = screencopy_mgr_capture_output,
    .capture_output_region = screencopy_mgr_capture_output_region,
    .destroy = screencopy_mgr_destroy,
};

static void bind_screencopy_mgr(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &zwlr_screencopy_manager_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &screencopy_mgr_impl, data, NULL);
}

bool swm_screencopy_init(struct swm_server *s) {
    wl_list_init(&s->screencopy_pending);
    s->screencopy_global = wl_global_create(s->display, &zwlr_screencopy_manager_v1_interface, 3,
                                            s, bind_screencopy_mgr);
    return s->screencopy_global != NULL;
}
