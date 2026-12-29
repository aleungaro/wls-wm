#define _GNU_SOURCE
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

/* ---------- wl_region (bounding-box tracking for opaque & input regions) ---------- */

struct swm_region {
    bool empty;
    int32_t x1, y1, x2, y2;
};

static int32_t clamp_reg_coord(int64_t v) {
    if (v < -SWM_MAX_BUFFER_DIM) return -SWM_MAX_BUFFER_DIM;
    if (v > SWM_MAX_BUFFER_DIM)  return SWM_MAX_BUFFER_DIM;
    return (int32_t)v;
}

static void region_resource_destroy(struct wl_resource *res) {
    struct swm_region *reg = wl_resource_get_user_data(res);
    free(reg);
}

static void region_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void region_add(struct wl_client *client, struct wl_resource *res,
                       int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    struct swm_region *reg = wl_resource_get_user_data(res);
    if (!reg || w <= 0 || h <= 0) return;
    int32_t rx1 = clamp_reg_coord((int64_t)x);
    int32_t ry1 = clamp_reg_coord((int64_t)y);
    int32_t rx2 = clamp_reg_coord((int64_t)x + (int64_t)w);
    int32_t ry2 = clamp_reg_coord((int64_t)y + (int64_t)h);
    if (rx2 <= rx1 || ry2 <= ry1) return;
    if (reg->empty) {
        reg->x1 = rx1; reg->y1 = ry1;
        reg->x2 = rx2; reg->y2 = ry2;
        reg->empty = false;
    } else {
        if (rx1 < reg->x1) reg->x1 = rx1;
        if (ry1 < reg->y1) reg->y1 = ry1;
        if (rx2 > reg->x2) reg->x2 = rx2;
        if (ry2 > reg->y2) reg->y2 = ry2;
    }
}

static void region_subtract(struct wl_client *client, struct wl_resource *res,
                            int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    struct swm_region *reg = wl_resource_get_user_data(res);
    if (!reg || reg->empty || w <= 0 || h <= 0) return;
    int32_t sx1 = clamp_reg_coord((int64_t)x);
    int32_t sy1 = clamp_reg_coord((int64_t)y);
    int32_t sx2 = clamp_reg_coord((int64_t)x + (int64_t)w);
    int32_t sy2 = clamp_reg_coord((int64_t)y + (int64_t)h);
    /* If subtracted rect covers the entire bounding box, mark region empty */
    if (sx1 <= reg->x1 && sy1 <= reg->y1 && sx2 >= reg->x2 && sy2 >= reg->y2) {
        reg->empty = true;
        reg->x1 = reg->y1 = reg->x2 = reg->y2 = 0;
    }
}

static const struct wl_region_interface region_impl = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

/* ---------- wl_subsurface / wl_subcompositor ---------- */

static void detach_subsurface(struct swm_surface *surf) {
    if (!surf) return;
    if (surf->parent) {
        wl_list_remove(&surf->sub_link);
        wl_list_init(&surf->sub_link);
        surf->parent = NULL;
    }
}

static void subsurface_resource_destroy(struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (!surf) return;
    if (surf->subsurface_res == res) {
        surf->subsurface_res = NULL;
    }
    detach_subsurface(surf);
    if (surf->server) swm_schedule_redraw(surf->server);
}

static void subsurface_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void subsurface_set_position(struct wl_client *client, struct wl_resource *res,
                                    int32_t x, int32_t y) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    (void)client;
    if (!surf) return;
    if (x < -SWM_MAX_BUFFER_DIM) x = -SWM_MAX_BUFFER_DIM;
    if (x > SWM_MAX_BUFFER_DIM)  x = SWM_MAX_BUFFER_DIM;
    if (y < -SWM_MAX_BUFFER_DIM) y = -SWM_MAX_BUFFER_DIM;
    if (y > SWM_MAX_BUFFER_DIM)  y = SWM_MAX_BUFFER_DIM;
    surf->pending_sub_x = x;
    surf->pending_sub_y = y;
    surf->sub_pos_dirty = true;
}

static void subsurface_place_above(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling_res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    struct swm_surface *sib = wl_resource_get_user_data(sibling_res);
    (void)client;
    if (!surf || !surf->parent || !sib || sib == surf) return;
    if (sib == surf->parent) {
        wl_list_remove(&surf->sub_link);
        wl_list_insert(&surf->parent->subsurfaces, &surf->sub_link);
    } else if (sib->parent == surf->parent) {
        wl_list_remove(&surf->sub_link);
        wl_list_insert(&sib->sub_link, &surf->sub_link);
    } else {
        wl_resource_post_error(res, WL_SUBSURFACE_ERROR_BAD_SURFACE, "not a sibling surface");
    }
}

static void subsurface_place_below(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling_res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    struct swm_surface *sib = wl_resource_get_user_data(sibling_res);
    (void)client;
    if (!surf || !surf->parent || !sib || sib == surf) return;
    if (sib == surf->parent) {
        wl_list_remove(&surf->sub_link);
        wl_list_insert(&surf->parent->subsurfaces, &surf->sub_link);
    } else if (sib->parent == surf->parent) {
        wl_list_remove(&surf->sub_link);
        wl_list_insert(sib->sub_link.prev, &surf->sub_link);
    } else {
        wl_resource_post_error(res, WL_SUBSURFACE_ERROR_BAD_SURFACE, "not a sibling surface");
    }
}

static void subsurface_set_sync(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}
static void subsurface_set_desync(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static void subcompositor_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

#define SWM_MAX_SUBSURFACE_DEPTH 16

static int surface_nesting_depth(const struct swm_surface *node) {
    int depth = 0;
    for (const struct swm_surface *cur = node; cur && cur->parent; cur = cur->parent) {
        depth++;
        if (depth >= SWM_MAX_SUBSURFACE_DEPTH) break;
    }
    return depth;
}

static int surface_subtree_height(const struct swm_surface *node, int limit) {
    if (!node || limit <= 0) return 0;
    int max_h = 0;
    struct swm_surface *child;
    wl_list_for_each(child, &node->subsurfaces, sub_link) {
        int h = 1 + surface_subtree_height(child, limit - 1);
        if (h > max_h) max_h = h;
        if (max_h >= limit) return limit;
    }
    return max_h;
}

static bool surface_is_ancestor(const struct swm_surface *ancestor, const struct swm_surface *node) {
    int guard = 0;
    for (const struct swm_surface *cur = node; cur; cur = cur->parent, guard++) {
        if (cur == ancestor) return true;
        if (guard >= SWM_MAX_SUBSURFACE_DEPTH) return true; /* fail closed on excessive depth */
    }
    return false;
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
                                         uint32_t id, struct wl_resource *surface_res,
                                         struct wl_resource *parent_res) {
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    struct swm_surface *parent = wl_resource_get_user_data(parent_res);
    if (!surf || !parent || surf == parent ||
        swm_surface_has_role(surf) ||
        surface_is_ancestor(surf, parent) ||
        surface_nesting_depth(parent) + 1 + surface_subtree_height(surf, SWM_MAX_SUBSURFACE_DEPTH) >= SWM_MAX_SUBSURFACE_DEPTH) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "invalid subsurface or parent surface");
        return;
    }
    struct wl_resource *sub = wl_resource_create(client, &wl_subsurface_interface,
                                                 wl_resource_get_version(res), id);
    if (!sub) {
        wl_client_post_no_memory(client);
        return;
    }
    surf->subsurface_res = sub;
    surf->parent = parent;
    wl_list_insert(parent->subsurfaces.prev, &surf->sub_link);
    wl_resource_set_implementation(sub, &subsurface_impl, surf, subsurface_resource_destroy);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = subcompositor_destroy,
    .get_subsurface = subcompositor_get_subsurface,
};

static void bind_subcompositor(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
    uint32_t v = version < 1 ? version : 1;
    struct wl_resource *res = wl_resource_create(client, &wl_subcompositor_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &subcompositor_impl, data, NULL);
}

/* ---------- wl_surface ---------- */

static void detach_pending_buffer(struct swm_surface *surf) {
    if (surf->pending_buffer) {
        wl_list_remove(&surf->pending_buf_destroy.link);
        wl_list_init(&surf->pending_buf_destroy.link);
        surf->pending_buffer = NULL;
    }
}

static void detach_current_buffer(struct swm_surface *surf) {
    if (surf->current_buffer) {
        wl_list_remove(&surf->current_buf_destroy.link);
        wl_list_init(&surf->current_buf_destroy.link);
        surf->current_buffer = NULL;
    }
}

static void on_pending_buf_destroy(struct wl_listener *listener, void *data) {
    struct swm_surface *surf = wl_container_of(listener, surf, pending_buf_destroy);
    (void)data;
    wl_list_remove(&surf->pending_buf_destroy.link);
    wl_list_init(&surf->pending_buf_destroy.link);
    surf->pending_buffer = NULL;
}

static void on_current_buf_destroy(struct wl_listener *listener, void *data) {
    struct swm_surface *surf = wl_container_of(listener, surf, current_buf_destroy);
    (void)data;
    wl_list_remove(&surf->current_buf_destroy.link);
    wl_list_init(&surf->current_buf_destroy.link);
    surf->current_buffer = NULL;
    if (!surf->vk_tex_owned) {
        surf->vk_tex = NULL;
    }
}

static void frame_cb_destroy(struct wl_resource *res) {
    struct swm_frame_cb *cb = wl_resource_get_user_data(res);
    if (!cb) return;
    wl_list_remove(&cb->link);
    free(cb);
}

static void surface_resource_destroy(struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (!surf) return;

    detach_pending_buffer(surf);
    detach_current_buffer(surf);

    struct swm_frame_cb *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &surf->pending_frame_cbs, link) {
        wl_resource_set_user_data(cb->resource, NULL);
        wl_list_remove(&cb->link);
        free(cb);
    }
    wl_list_for_each_safe(cb, tmp, &surf->frame_cbs, link) {
        wl_resource_set_user_data(cb->resource, NULL);
        wl_list_remove(&cb->link);
        free(cb);
    }

    if (surf->vk_tex && surf->vk_tex_owned && surf->server->vk) {
        swm_vk_retire_texture(surf->server->vk, surf->vk_tex);
    }
    surf->vk_tex = NULL;
    surf->vk_tex_owned = false;

    if (surf->fractional_scale_res) {
        wl_resource_set_user_data(surf->fractional_scale_res, NULL);
        surf->fractional_scale_res = NULL;
    }
    if (surf->viewport_res) {
        wl_resource_set_user_data(surf->viewport_res, NULL);
        surf->viewport_res = NULL;
    }
    if (surf->syncobj) {
        swm_syncobj_surface_on_wl_destroy(surf);
    }
    if (surf->subsurface_res) {
        wl_resource_set_user_data(surf->subsurface_res, NULL);
        surf->subsurface_res = NULL;
    }
    detach_subsurface(surf);
    struct swm_surface *child, *child_tmp;
    wl_list_for_each_safe(child, child_tmp, &surf->subsurfaces, sub_link) {
        detach_subsurface(child);
    }

    if (surf->view) {
        surf->view->surface = NULL;
    }
    if (surf->popup) {
        surf->popup->surface = NULL;
    }
    if (surf->lock_surface) {
        swm_lock_surface_on_wl_destroy(surf->lock_surface);
        surf->lock_surface = NULL;
    }
    if (surf->im_popup) {
        swm_im_popup_on_wl_destroy(surf->im_popup);
        surf->im_popup = NULL;
    }
    if (surf->server && surf->server->cursor_surface == surf) {
        surf->server->cursor_surface = NULL;
        if (surf->server->cursor_mode == SWM_CURSOR_SURFACE) {
            swm_cursor_set_shape(surf->server, 1 /* default */);
        }
    }
    if (surf->server) {
        swm_dnd_on_surface_destroy(surf->server, surf);
        swm_text_input_on_surface_destroy(surf->server, surf);
    }
    if (surf->layer_surface) {
        struct swm_layer_surface *ls = surf->layer_surface;
        struct swm_server *s = surf->server;
        ls->surface = NULL;
        ls->mapped = false;
        if (s) {
            if (s->layer_kb_focus == ls) {
                swm_seat_set_layer_keyboard_focus(s, NULL);
            }
            if (s->layer_ptr_focus == ls) {
                s->layer_ptr_focus = NULL;
            }
            swm_layer_arrange(s);
            swm_schedule_redraw(s);
        }
    }

    wl_list_remove(&surf->link);
    free(surf);
}

static void surface_destroy(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static void surface_attach(struct wl_client *client, struct wl_resource *res,
                           struct wl_resource *buffer, int32_t x, int32_t y) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    detach_pending_buffer(surf);
    surf->pending_buffer = buffer;
    if (buffer) {
        wl_resource_add_destroy_listener(buffer, &surf->pending_buf_destroy);
    }
    surf->has_pending_buffer = true;
}

static void accumulate_damage_rect(struct swm_surface *surf,
                                   int64_t x1, int64_t y1, int64_t x2, int64_t y2) {
    if (x2 <= 0 || y2 <= 0 || x1 >= SWM_MAX_BUFFER_DIM || y1 >= SWM_MAX_BUFFER_DIM) {
        return;
    }
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > SWM_MAX_BUFFER_DIM) x2 = SWM_MAX_BUFFER_DIM;
    if (y2 > SWM_MAX_BUFFER_DIM) y2 = SWM_MAX_BUFFER_DIM;
    if (x2 <= x1 || y2 <= y1) return;

    if (!surf->pending_dmg_has_rect) {
        surf->pending_dmg_x1 = (int32_t)x1;
        surf->pending_dmg_y1 = (int32_t)y1;
        surf->pending_dmg_x2 = (int32_t)x2;
        surf->pending_dmg_y2 = (int32_t)y2;
        surf->pending_dmg_has_rect = true;
    } else {
        if ((int32_t)x1 < surf->pending_dmg_x1) surf->pending_dmg_x1 = (int32_t)x1;
        if ((int32_t)y1 < surf->pending_dmg_y1) surf->pending_dmg_y1 = (int32_t)y1;
        if ((int32_t)x2 > surf->pending_dmg_x2) surf->pending_dmg_x2 = (int32_t)x2;
        if ((int32_t)y2 > surf->pending_dmg_y2) surf->pending_dmg_y2 = (int32_t)y2;
    }
}

static void surface_damage(struct wl_client *client, struct wl_resource *res,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    (void)client;
    if (!surf || w <= 0 || h <= 0) return;
    surf->pending_damaged = true;
    if (surf->has_vp_dst) {
        surf->pending_dmg_full = true;
        return;
    }
    int64_t sc = surf->buffer_scale > 0 ? (int64_t)surf->buffer_scale : 1;
    int64_t x1 = (int64_t)x * sc;
    int64_t y1 = (int64_t)y * sc;
    int64_t x2 = ((int64_t)x + (int64_t)w) * sc;
    int64_t y2 = ((int64_t)y + (int64_t)h) * sc;
    accumulate_damage_rect(surf, x1, y1, x2, y2);
}

static void surface_damage_buffer(struct wl_client *client, struct wl_resource *res,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    (void)client;
    if (!surf || w <= 0 || h <= 0) return;
    surf->pending_damaged = true;
    accumulate_damage_rect(surf, (int64_t)x, (int64_t)y,
                           (int64_t)x + (int64_t)w, (int64_t)y + (int64_t)h);
}

static void surface_frame(struct wl_client *client, struct wl_resource *res, uint32_t callback_id) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    struct wl_resource *cb_res = wl_resource_create(client, &wl_callback_interface, 1, callback_id);
    if (!cb_res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_frame_cb *cb = calloc(1, sizeof(*cb));
    if (!cb) {
        wl_resource_destroy(cb_res);
        wl_client_post_no_memory(client);
        return;
    }
    cb->resource = cb_res;
    wl_resource_set_implementation(cb_res, NULL, cb, frame_cb_destroy);
    wl_list_insert(surf->pending_frame_cbs.prev, &cb->link);
}

static void surface_set_opaque_region(struct wl_client *client, struct wl_resource *res,
                                      struct wl_resource *region) {
    (void)client;
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (!surf) return;
    surf->pending_opaque_dirty = true;
    if (!region) {
        surf->pending_has_opaque_region = false;
        surf->pending_opaque_empty = true;
        surf->pending_opaque_x1 = surf->pending_opaque_y1 = 0;
        surf->pending_opaque_x2 = surf->pending_opaque_y2 = 0;
        return;
    }
    struct swm_region *reg = wl_resource_get_user_data(region);
    if (!reg || reg->empty) {
        surf->pending_has_opaque_region = true;
        surf->pending_opaque_empty = true;
        surf->pending_opaque_x1 = surf->pending_opaque_y1 = 0;
        surf->pending_opaque_x2 = surf->pending_opaque_y2 = 0;
    } else {
        surf->pending_has_opaque_region = true;
        surf->pending_opaque_empty = false;
        surf->pending_opaque_x1 = reg->x1;
        surf->pending_opaque_y1 = reg->y1;
        surf->pending_opaque_x2 = reg->x2;
        surf->pending_opaque_y2 = reg->y2;
    }
}

static void surface_set_input_region(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *region) {
    (void)client;
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (!surf) return;
    surf->pending_input_dirty = true;
    if (!region) {
        surf->pending_has_input_region = false;
        surf->pending_input_empty = false;
        surf->pending_input_x1 = surf->pending_input_y1 = 0;
        surf->pending_input_x2 = surf->pending_input_y2 = 0;
        return;
    }
    struct swm_region *reg = wl_resource_get_user_data(region);
    if (!reg || reg->empty) {
        surf->pending_has_input_region = true;
        surf->pending_input_empty = true;
        surf->pending_input_x1 = surf->pending_input_y1 = 0;
        surf->pending_input_x2 = surf->pending_input_y2 = 0;
    } else {
        surf->pending_has_input_region = true;
        surf->pending_input_empty = false;
        surf->pending_input_x1 = reg->x1;
        surf->pending_input_y1 = reg->y1;
        surf->pending_input_x2 = reg->x2;
        surf->pending_input_y2 = reg->y2;
    }
}
static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res,
                                         int32_t transform) {}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res,
                                     int32_t scale) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    (void)client;
    if (surf && scale > 0) {
        if (scale > 16) scale = 16;
        surf->buffer_scale = scale;
    }
}

static bool surface_is_visible(const struct swm_server *s, const struct swm_surface *surf) {
    if (!s || !surf) return false;
    if (surf == s->cursor_surface && s->cursor_mode == SWM_CURSOR_SURFACE) return true;
    if (surf == s->dnd_icon) return true;
    const struct swm_surface *root = surf;
    for (int depth = 0; root->parent && depth < 16; depth++) {
        root = root->parent;
    }
    if (s->session_lock_active) {
        return root->lock_surface != NULL;
    }
    if (root->view) {
        return root->view->mapped && swm_layout_is_view_visible(&s->layout, root->view);
    }
    if (root->popup && root->popup->parent_view) {
        return root->popup->mapped &&
               swm_layout_is_view_visible(&s->layout, root->popup->parent_view);
    }
    return true;
}

static void surface_upload_shm_now(struct swm_server *s, struct swm_surface *surf,
                                   int32_t dmg_x1, int32_t dmg_y1,
                                   int32_t dmg_x2, int32_t dmg_y2,
                                   bool dmg_has_rect, bool dmg_full) {
    if (!s || !surf || !surf->current_buffer) return;
    struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->current_buffer);
    if (!shm) return;

    wl_shm_buffer_begin_access(shm);
    int32_t w = wl_shm_buffer_get_width(shm);
    int32_t h = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    uint32_t fmt = wl_shm_buffer_get_format(shm);
    void *data = wl_shm_buffer_get_data(shm);

    bool valid_fmt = (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888);
    bool valid_dim = (w > 0 && h > 0 && w <= SWM_MAX_BUFFER_DIM &&
                      h <= SWM_MAX_BUFFER_DIM && stride > 0 && (stride & 3) == 0 &&
                      (uint64_t)stride >= (uint64_t)w * (uint64_t)4);

    if (valid_fmt && valid_dim && data) {
        surf->width = w;
        surf->height = h;
        surf->is_opaque = (fmt == WL_SHM_FORMAT_XRGB8888);
        surf->is_y_inverted = false;

        if (surf == s->cursor_surface && s->cursor_mode == SWM_CURSOR_SURFACE) {
            swm_cursor_upload_shm(s, data, w, h, stride, fmt, surf->buffer_scale);
        } else if (s->vk) {
            int32_t dx = 0, dy = 0, dw = w, dh = h;
            bool full = dmg_full || !dmg_has_rect;
            if (!full) {
                if (dmg_x1 < 0) dmg_x1 = 0;
                if (dmg_y1 < 0) dmg_y1 = 0;
                if (dmg_x2 > w) dmg_x2 = w;
                if (dmg_y2 > h) dmg_y2 = h;
                if (dmg_x2 > dmg_x1 && dmg_y2 > dmg_y1) {
                    dx = dmg_x1;
                    dy = dmg_y1;
                    dw = dmg_x2 - dmg_x1;
                    dh = dmg_y2 - dmg_y1;
                } else {
                    full = true;
                }
            }
            swm_vk_upload_shm(s->vk, surf, data, (uint32_t)w, (uint32_t)h,
                              (uint32_t)stride, fmt, dx, dy, dw, dh, full);
        }
    }
    wl_shm_buffer_end_access(shm);
    surf->buffer_dirty = false;
    surf->deferred_dmg_has_rect = false;
    surf->deferred_dmg_full = false;
    surf->deferred_dmg_x1 = surf->deferred_dmg_y1 = 0;
    surf->deferred_dmg_x2 = surf->deferred_dmg_y2 = 0;
    /* SHM was copied into GPU staging memory; safe to release immediately (once) */
    if (surf->current_buffer && !surf->current_buf_released) {
        wl_buffer_send_release(surf->current_buffer);
        surf->current_buf_released = true;
    }
}

void swm_surfaces_flush_deferred_shm(struct swm_server *s) {
    if (!s || !s->vk) return;
    struct swm_surface *surf;
    wl_list_for_each(surf, &s->surfaces, link) {
        if (surf->buffer_dirty && surf->current_buffer && surface_is_visible(s, surf)) {
            if (wl_shm_buffer_get(surf->current_buffer)) {
                surface_upload_shm_now(s, surf,
                                       surf->deferred_dmg_x1, surf->deferred_dmg_y1,
                                       surf->deferred_dmg_x2, surf->deferred_dmg_y2,
                                       surf->deferred_dmg_has_rect, surf->deferred_dmg_full);
            }
        }
    }
}

static void surface_commit(struct wl_client *client, struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    struct swm_server *s = surf->server;
    (void)client;

    bool was_visible = surface_is_visible(s, surf);
    bool visual_change = false;
    bool had_frame_cbs = !wl_list_empty(&surf->pending_frame_cbs);
    wl_list_insert_list(surf->frame_cbs.prev, &surf->pending_frame_cbs);
    wl_list_init(&surf->pending_frame_cbs);

    /* Apply double-buffered wp_viewport state atomically on commit */
    if (surf->pending_vp_src_dirty) {
        surf->has_vp_src = surf->pending_has_vp_src;
        surf->vp_src_x = surf->pending_vp_src_x;
        surf->vp_src_y = surf->pending_vp_src_y;
        surf->vp_src_w = surf->pending_vp_src_w;
        surf->vp_src_h = surf->pending_vp_src_h;
        surf->pending_vp_src_dirty = false;
        visual_change = true;
    }
    if (surf->pending_vp_dst_dirty) {
        surf->has_vp_dst = surf->pending_has_vp_dst;
        surf->vp_dst_w = surf->pending_vp_dst_w;
        surf->vp_dst_h = surf->pending_vp_dst_h;
        surf->pending_vp_dst_dirty = false;
        visual_change = true;
    }
    if (surf->pending_opaque_dirty) {
        surf->has_opaque_region = surf->pending_has_opaque_region;
        surf->opaque_empty = surf->pending_opaque_empty;
        surf->opaque_x1 = surf->pending_opaque_x1;
        surf->opaque_y1 = surf->pending_opaque_y1;
        surf->opaque_x2 = surf->pending_opaque_x2;
        surf->opaque_y2 = surf->pending_opaque_y2;
        surf->pending_opaque_dirty = false;
        visual_change = true;
    }
    if (surf->pending_input_dirty) {
        surf->has_input_region = surf->pending_has_input_region;
        surf->input_empty = surf->pending_input_empty;
        surf->input_x1 = surf->pending_input_x1;
        surf->input_y1 = surf->pending_input_y1;
        surf->input_x2 = surf->pending_input_x2;
        surf->input_y2 = surf->pending_input_y2;
        surf->pending_input_dirty = false;
    }
    /* Apply double-buffered xdg_surface window geometry on commit */
    if (surf->view && surf->view->pending_geom_dirty) {
        surf->view->geom_x = surf->view->pending_geom_x;
        surf->view->geom_y = surf->view->pending_geom_y;
        surf->view->geom_w = surf->view->pending_geom_w;
        surf->view->geom_h = surf->view->pending_geom_h;
        surf->view->has_geom = surf->view->pending_has_geom;
        surf->view->pending_geom_dirty = false;
        visual_change = true;
    }
    if (surf->popup && surf->popup->pending_geom_dirty) {
        surf->popup->geom_x = surf->popup->pending_geom_x;
        surf->popup->geom_y = surf->popup->pending_geom_y;
        surf->popup->geom_w = surf->popup->pending_geom_w;
        surf->popup->geom_h = surf->popup->pending_geom_h;
        surf->popup->has_geom = surf->popup->pending_has_geom;
        surf->popup->pending_geom_dirty = false;
        visual_change = true;
    }

    int32_t dmg_x1 = surf->pending_dmg_x1;
    int32_t dmg_y1 = surf->pending_dmg_y1;
    int32_t dmg_x2 = surf->pending_dmg_x2;
    int32_t dmg_y2 = surf->pending_dmg_y2;
    bool dmg_has_rect = surf->pending_dmg_has_rect;
    bool dmg_full = surf->pending_dmg_full;
    surf->pending_dmg_has_rect = false;
    surf->pending_dmg_full = false;
    surf->pending_dmg_x1 = surf->pending_dmg_y1 = 0;
    surf->pending_dmg_x2 = surf->pending_dmg_y2 = 0;

    struct swm_syncobj_release *prev_syncobj_rel = NULL;
    if (surf->syncobj) {
        bool has_buf = (surf->has_pending_buffer && surf->pending_buffer != NULL);
        bool is_dma = has_buf && swm_buffer_is_dmabuf(surf->pending_buffer);
        if (!swm_syncobj_surface_commit(surf, surf->has_pending_buffer, has_buf, is_dma,
                                        &prev_syncobj_rel)) {
            return;
        }
    }

    if (surf->has_pending_buffer) {
        struct wl_resource *next_buf = surf->pending_buffer;
        detach_pending_buffer(surf);

        if (surf->current_buffer && surf->current_buffer != next_buf &&
            !surf->current_buf_released) {
            struct swm_dmabuf *old_dma = swm_dmabuf_from_resource(surf->current_buffer);
            if (old_dma && old_dma->scanout_refs > 0) {
                /* Defer wl_buffer.release & explicit-sync release until KMS retires scanout buffer */
                old_dma->release_pending = true;
                if (prev_syncobj_rel) {
                    if (old_dma->pending_syncobj_release) {
                        swm_syncobj_release_signal_and_free(old_dma->pending_syncobj_release);
                    }
                    old_dma->pending_syncobj_release = prev_syncobj_rel;
                    prev_syncobj_rel = NULL;
                }
            } else if (old_dma && old_dma->vk_tex && s->vk &&
                       swm_vk_defer_buffer_release_ex(s->vk, surf->current_buffer,
                                                      prev_syncobj_rel)) {
                /* Defer wl_buffer.release & syncobj release until in-flight Vulkan fence signals */
                prev_syncobj_rel = NULL;
                swm_pacing_schedule_release_poll(s, true);
            } else {
                wl_buffer_send_release(surf->current_buffer);
            }
            surf->current_buf_released = true;
        }
        if (prev_syncobj_rel) {
            if (s->vk && swm_vk_defer_buffer_release_ex(s->vk, NULL, prev_syncobj_rel)) {
                swm_pacing_schedule_release_poll(s, true);
            } else {
                swm_syncobj_release_signal_and_free(prev_syncobj_rel);
            }
            prev_syncobj_rel = NULL;
        }
        detach_current_buffer(surf);
        /* Clear non-owned (DMA-BUF) texture pointer immediately before upload/import (WS3) */
        if (!surf->vk_tex_owned) {
            surf->vk_tex = NULL;
        }

        surf->current_buffer = next_buf;
        surf->current_buf_released = false;
        if (next_buf) {
            wl_resource_add_destroy_listener(next_buf, &surf->current_buf_destroy);
            surf->has_buffer = true;
            if (!dmg_has_rect) {
                dmg_full = true;
            }
        } else {
            surf->has_buffer = false;
            surf->sent_output_enter = false;
            if (surf->vk_tex) {
                if (surf->vk_tex_owned && s->vk) {
                    swm_vk_retire_texture(s->vk, surf->vk_tex);
                }
                surf->vk_tex = NULL;
                surf->vk_tex_owned = false;
            }
        }
        surf->has_pending_buffer = false;
        surf->buffer_dirty = true;
        visual_change = true;
    } else if (surf->pending_damaged) {
        surf->buffer_dirty = true;
        visual_change = true;
    }
    surf->pending_damaged = false;

    if (prev_syncobj_rel) {
        if (s->vk && swm_vk_defer_buffer_release_ex(s->vk, NULL, prev_syncobj_rel)) {
            swm_pacing_schedule_release_poll(s, true);
        } else {
            swm_syncobj_release_signal_and_free(prev_syncobj_rel);
        }
        prev_syncobj_rel = NULL;
    }

    /* Upload / import committed buffer into Vulkan texture */
    if (surf->current_buffer && surf->buffer_dirty) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->current_buffer);
        if (shm) {
            bool is_cursor = (surf == s->cursor_surface && s->cursor_mode == SWM_CURSOR_SURFACE);
            bool deferred = !is_cursor &&
                            ((s->backend && s->backend->present_deferred) ||
                             (surf->view && surf->view->mapped && !was_visible));
            if (deferred) {
                /* Record dimensions and accumulate damage without staging into Vulkan while deferred */
                int32_t w = wl_shm_buffer_get_width(shm);
                int32_t h = wl_shm_buffer_get_height(shm);
                int32_t stride = wl_shm_buffer_get_stride(shm);
                uint32_t fmt = wl_shm_buffer_get_format(shm);
                if ((fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888) &&
                    w > 0 && h > 0 && w <= SWM_MAX_BUFFER_DIM && h <= SWM_MAX_BUFFER_DIM &&
                    stride > 0 && (stride & 3) == 0 && (uint64_t)stride >= (uint64_t)w * 4ULL) {
                    if (surf->width != w || surf->height != h) {
                        surf->deferred_dmg_full = true;
                    }
                    surf->width = w;
                    surf->height = h;
                    surf->is_opaque = (fmt == WL_SHM_FORMAT_XRGB8888);
                    surf->is_y_inverted = false;
                }
                if (dmg_full || !dmg_has_rect) {
                    surf->deferred_dmg_full = true;
                } else if (!surf->deferred_dmg_full) {
                    if (!surf->deferred_dmg_has_rect) {
                        surf->deferred_dmg_x1 = dmg_x1;
                        surf->deferred_dmg_y1 = dmg_y1;
                        surf->deferred_dmg_x2 = dmg_x2;
                        surf->deferred_dmg_y2 = dmg_y2;
                        surf->deferred_dmg_has_rect = true;
                    } else {
                        if (dmg_x1 < surf->deferred_dmg_x1) surf->deferred_dmg_x1 = dmg_x1;
                        if (dmg_y1 < surf->deferred_dmg_y1) surf->deferred_dmg_y1 = dmg_y1;
                        if (dmg_x2 > surf->deferred_dmg_x2) surf->deferred_dmg_x2 = dmg_x2;
                        if (dmg_y2 > surf->deferred_dmg_y2) surf->deferred_dmg_y2 = dmg_y2;
                    }
                }
            } else {
                if (surf->deferred_dmg_full) {
                    dmg_full = true;
                } else if (surf->deferred_dmg_has_rect) {
                    if (!dmg_has_rect) {
                        dmg_x1 = surf->deferred_dmg_x1;
                        dmg_y1 = surf->deferred_dmg_y1;
                        dmg_x2 = surf->deferred_dmg_x2;
                        dmg_y2 = surf->deferred_dmg_y2;
                        dmg_has_rect = true;
                    } else {
                        if (surf->deferred_dmg_x1 < dmg_x1) dmg_x1 = surf->deferred_dmg_x1;
                        if (surf->deferred_dmg_y1 < dmg_y1) dmg_y1 = surf->deferred_dmg_y1;
                        if (surf->deferred_dmg_x2 > dmg_x2) dmg_x2 = surf->deferred_dmg_x2;
                        if (surf->deferred_dmg_y2 > dmg_y2) dmg_y2 = surf->deferred_dmg_y2;
                    }
                }
                surface_upload_shm_now(s, surf, dmg_x1, dmg_y1, dmg_x2, dmg_y2,
                                       dmg_has_rect, dmg_full);
            }
        } else if (swm_buffer_is_dmabuf(surf->current_buffer)) {
            struct swm_dmabuf *dma = swm_dmabuf_from_resource(surf->current_buffer);
            if (dma) {
                surf->width = (int32_t)dma->width;
                surf->height = (int32_t)dma->height;
                /* FourCC XRGB8888 / XBGR8888 have opaque alpha */
                surf->is_opaque = (dma->format == 0x34325258u || dma->format == 0x34324258u);
                surf->is_y_inverted = (dma->flags & 1u) != 0;
                if (s->vk) {
                    swm_vk_import_dmabuf(s->vk, surf, dma);
                }
            }
            surf->buffer_dirty = false;
        } else {
            surf->buffer_dirty = false;
        }
    }

    /* Latch pending subsurface positions for self and direct children */
    if (surf->sub_pos_dirty) {
        surf->sub_x = surf->pending_sub_x;
        surf->sub_y = surf->pending_sub_y;
        surf->sub_pos_dirty = false;
        visual_change = true;
    }
    struct swm_surface *sub;
    wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
        if (sub->sub_pos_dirty) {
            sub->sub_x = sub->pending_sub_x;
            sub->sub_y = sub->pending_sub_y;
            sub->sub_pos_dirty = false;
            visual_change = true;
        }
    }

    /* Unlock opaque pipeline for ARGB8888 surfaces whose opaque_region covers the full surface */
    if (surf->has_buffer && !surf->is_opaque &&
        surf->has_opaque_region && !surf->opaque_empty &&
        surf->width > 0 && surf->height > 0) {
        double bscale = surf->buffer_scale > 0 ? (double)surf->buffer_scale : 1.0;
        double lw = (surf->has_vp_dst && surf->vp_dst_w > 0)
            ? (double)surf->vp_dst_w : ((double)surf->width / bscale);
        double lh = (surf->has_vp_dst && surf->vp_dst_h > 0)
            ? (double)surf->vp_dst_h : ((double)surf->height / bscale);
        if ((double)surf->opaque_x1 <= 0.0 && (double)surf->opaque_y1 <= 0.0 &&
            (double)surf->opaque_x2 >= lw - 0.5 && (double)surf->opaque_y2 >= lh - 0.5) {
            surf->is_opaque = true;
        }
    }

    /* Notify wl_surface.enter(wl_output) once when first buffer commits */
    if (surf->has_buffer && !surf->sent_output_enter) {
        swm_surface_send_output_enter(surf);
    }

    /* Handle ext-session-lock surface lifecycle */
    if (surf->lock_surface) {
        visual_change = true;
        swm_lock_surface_commit(surf->lock_surface);
    }

    /* Handle input-method-v2 popup surface lifecycle */
    if (surf->im_popup) {
        visual_change = true;
        swm_im_popup_commit(surf->im_popup);
    }

    /* Handle wlr-layer-shell surface lifecycle */
    if (surf->layer_surface) {
        if (surf->layer_surface->pending_dirty || !surf->layer_surface->configured ||
            surf->layer_surface->mapped != surf->has_buffer) {
            visual_change = true;
        }
        swm_layer_surface_commit(surf->layer_surface);
    }

    /* Handle xdg_popup lifecycle */
    if (surf->popup) {
        if (!surf->popup->configured || surf->popup->mapped != surf->has_buffer) {
            visual_change = true;
        }
        swm_popup_commit(surf->popup);
    }

    /* Handle xdg_toplevel lifecycle */
    if (surf->view && surf->view->xdg_toplevel) {
        struct swm_view *view = surf->view;
        if (!view->configured) {
            /* Initial commit without buffer: compute initial tile size without inserting into layout/focus (WS4) */
            if (view->w <= 0.0 || view->h <= 0.0) {
                double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
                double margin = swm_snap_px(s->layout.outer_margin, sc);
                double usable_w = swm_snap_px(s->layout.viewport_w - s->layout.strut_left -
                                              s->layout.strut_right - 2.0 * margin, sc);
                double usable_h = swm_snap_px(s->layout.viewport_h - s->layout.strut_top -
                                              s->layout.strut_bottom - 2.0 * margin, sc);
                if (usable_w < 160.0) usable_w = 160.0;
                if (usable_h < 100.0) usable_h = 100.0;
                double frac = 0.5;
                if (s->layout.width_preset_count > 1 && !s->layout.width_presets[1].is_px) {
                    frac = s->layout.width_presets[1].value;
                }
                double init_w = swm_snap_px(usable_w * frac, sc);
                if (init_w < 160.0) init_w = 160.0;
                view->w = init_w;
                view->h = usable_h;
            }
            view->configured = true;
            swm_view_configure(view);
        } else if (surf->has_buffer && !view->mapped) {
            view->mapped = true;
            visual_change = true;
            swm_log(SWM_LOG_DEBUG, "wls-wm", "mapped view (%dx%d, app_id=%s, title=%s)",
                    surf->width, surf->height,
                    view->app_id ? view->app_id : "",
                    view->title ? view->title : "(untitled)");
            if (!view->column && !view->floating) {
                if (view->parent_view && view->parent_view->mapped) {
                    double buf_sc = surf->buffer_scale > 0 ? (double)surf->buffer_scale : 1.0;
                    double dw = (view->has_geom && view->geom_w > 0) ? (double)view->geom_w
                        : ((surf->has_vp_dst && surf->vp_dst_w > 0) ? (double)surf->vp_dst_w
                           : (double)surf->width / buf_sc);
                    double dh = (view->has_geom && view->geom_h > 0) ? (double)view->geom_h
                        : ((surf->has_vp_dst && surf->vp_dst_h > 0) ? (double)surf->vp_dst_h
                           : (double)surf->height / buf_sc);
                    swm_layout_add_floating_over_parent(&s->layout, view, dw, dh);
                } else {
                    swm_layout_add_view(&s->layout, view);
                }
            }
            /* Re-check Remember rules now that title/app_id are guaranteed set */
            swm_layout_apply_view_rules(&s->layout, &s->config, view);
            swm_configure_all_views(s);
            swm_seat_set_keyboard_focus(s, view);
            swm_ipc_mark_dirty(s);
        } else if (!surf->has_buffer && view->mapped) {
            view->mapped = false;
            visual_change = true;
            if (s->drag_view == view) {
                s->drag_view = NULL;
                s->drag_mode = SWM_DRAG_NONE;
            }
            swm_layout_remove_view(&s->layout, view);
            swm_configure_all_views(s);
            swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
            swm_ipc_mark_dirty(s);
        }
    }

    bool now_visible = surface_is_visible(s, surf);
    if (visual_change && (was_visible || now_visible)) {
        swm_schedule_redraw(s);
    } else if (had_frame_cbs || !wl_list_empty(&surf->frame_cbs)) {
        swm_schedule_frame_done_only(s);
    }
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
};

void swm_surface_send_frame_done(struct swm_surface *surf, uint32_t time_ms) {
    struct swm_frame_cb *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &surf->frame_cbs, link) {
        wl_callback_send_done(cb->resource, time_ms);
        wl_resource_destroy(cb->resource);
    }
}

/* ---------- wl_compositor ---------- */

static void compositor_create_surface(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    if (s) {
        int client_surfs = 0;
        struct swm_surface *it;
        wl_list_for_each(it, &s->surfaces, link) {
            if (it->resource && wl_resource_get_client(it->resource) == client) {
                client_surfs++;
            }
        }
        if (client_surfs >= SWM_MAX_SURFACES_PER_CLIENT) {
            swm_log(SWM_LOG_WARN, "wl",
                    "per-client wl_surface cap (%d) exceeded; rejecting surface creation",
                    SWM_MAX_SURFACES_PER_CLIENT);
            wl_client_post_no_memory(client);
            return;
        }
    }
    struct wl_resource *surf_res = wl_resource_create(client, &wl_surface_interface,
                                                      wl_resource_get_version(res), id);
    if (!surf_res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_surface *surf = calloc(1, sizeof(*surf));
    if (!surf) {
        wl_resource_destroy(surf_res);
        wl_client_post_no_memory(client);
        return;
    }
    surf->server = s;
    surf->resource = surf_res;
    surf->buffer_scale = 1;
    wl_list_init(&surf->subsurfaces);
    wl_list_init(&surf->sub_link);
    surf->pending_buf_destroy.notify = on_pending_buf_destroy;
    surf->current_buf_destroy.notify = on_current_buf_destroy;
    wl_list_init(&surf->pending_buf_destroy.link);
    wl_list_init(&surf->current_buf_destroy.link);
    wl_list_init(&surf->pending_frame_cbs);
    wl_list_init(&surf->frame_cbs);
    wl_list_insert(&s->surfaces, &surf->link);

    wl_resource_set_implementation(surf_res, &surface_impl, surf, surface_resource_destroy);
}

static void compositor_create_region(struct wl_client *client, struct wl_resource *res,
                                     uint32_t id) {
    struct wl_resource *reg_res = wl_resource_create(client, &wl_region_interface,
                                                     wl_resource_get_version(res), id);
    if (!reg_res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_region *reg = calloc(1, sizeof(*reg));
    if (!reg) {
        wl_resource_destroy(reg_res);
        wl_client_post_no_memory(client);
        return;
    }
    reg->empty = true;
    wl_resource_set_implementation(reg_res, &region_impl, reg, region_resource_destroy);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
    uint32_t v = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &compositor_impl, data, NULL);
}

/* ---------- wl_output ---------- */

struct swm_output_res {
    struct wl_resource *resource;
    struct wl_list link;
    char output_name[32];
    bool is_primary;
};

static void output_resource_destroy(struct wl_resource *res) {
    struct swm_output_res *out = wl_resource_get_user_data(res);
    if (!out) return;
    wl_list_remove(&out->link);
    free(out);
}

static void output_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_output_interface output_impl = {
    .release = output_release,
};

static const char *resolve_primary_output_name(const struct swm_server *s) {
    if (!s) return "wls-wm-0";
    const char *oname = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
        ? s->backend->ops->get_output_name(s->backend) : NULL;
    if (oname && oname[0] != '\0') return oname;
    for (int i = 0; i < s->output_head_count; i++) {
        if (s->output_heads[i].enabled && s->output_heads[i].name[0] != '\0') {
            return s->output_heads[i].name;
        }
    }
    return "wls-wm-0";
}

static int find_output_head_by_name(const struct swm_server *s, const char *name) {
    if (!s || !name || name[0] == '\0') return -1;
    for (int i = 0; i < s->output_head_count; i++) {
        if (strcmp(s->output_heads[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

const char *swm_output_resource_name(struct wl_resource *output_res) {
    if (!output_res || !wl_resource_instance_of(output_res, &wl_output_interface, &output_impl)) {
        return NULL;
    }
    struct swm_output_res *out = wl_resource_get_user_data(output_res);
    return (out && out->output_name[0] != '\0') ? out->output_name : NULL;
}

bool swm_output_resource_is_primary(struct wl_resource *output_res) {
    if (!output_res || !wl_resource_instance_of(output_res, &wl_output_interface, &output_impl)) {
        return true;
    }
    struct swm_output_res *out = wl_resource_get_user_data(output_res);
    return out ? out->is_primary : true;
}

int swm_output_resource_head_idx(const struct swm_server *s, struct wl_resource *output_res) {
    if (!s || s->output_head_count <= 0) return -1;
    if (output_res && wl_resource_instance_of(output_res, &wl_output_interface, &output_impl)) {
        struct swm_output_res *out = wl_resource_get_user_data(output_res);
        if (out && !out->is_primary && out->output_name[0] != '\0') {
            return find_output_head_by_name(s, out->output_name);
        }
    }
    const char *pname = resolve_primary_output_name(s);
    int idx = find_output_head_by_name(s, pname);
    if (idx >= 0) return idx;
    for (int i = 0; i < s->output_head_count; i++) {
        if (s->output_heads[i].enabled) return i;
    }
    return -1;
}

static void resolve_output_res_props(const struct swm_server *s, const struct swm_output_res *out,
                                     int32_t *out_x, int32_t *out_y,
                                     int32_t *out_pw_mm, int32_t *out_ph_mm,
                                     int32_t *out_w, int32_t *out_h,
                                     int32_t *out_hz_mhz, double *out_scale,
                                     const char **out_name, const char **out_desc) {
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int32_t w = (int32_t)llround(s->layout.viewport_w * sc);
    int32_t h = (int32_t)llround(s->layout.viewport_h * sc);
    int32_t hz_mhz = (s->config.output_hz > 0 ? s->config.output_hz : 60) * 1000;
    int32_t x = 0, y = 0, pw_mm = 340, ph_mm = 190;
    const char *name = resolve_primary_output_name(s);
    const char *desc = "wls-wm primary output";

    int hidx = -1;
    if (out && !out->is_primary && out->output_name[0] != '\0') {
        name = out->output_name;
        desc = "wls-wm secondary output";
        hidx = find_output_head_by_name(s, out->output_name);
    } else {
        hidx = find_output_head_by_name(s, name);
    }
    if (hidx >= 0 && hidx < s->output_head_count) {
        const struct swm_output_head *hd = &s->output_heads[hidx];
        x = hd->x;
        y = hd->y;
        if (hd->phys_w_mm > 0) pw_mm = hd->phys_w_mm;
        if (hd->phys_h_mm > 0) ph_mm = hd->phys_h_mm;
        if (hd->description[0] != '\0') desc = hd->description;
        if (!out || !out->is_primary) {
            if (hd->scale > 0.0) sc = hd->scale;
            if (hd->current_mode_idx >= 0 && hd->current_mode_idx < hd->mode_count) {
                w = hd->modes[hd->current_mode_idx].width;
                h = hd->modes[hd->current_mode_idx].height;
                if (hd->modes[hd->current_mode_idx].refresh_mhz > 0) {
                    hz_mhz = hd->modes[hd->current_mode_idx].refresh_mhz;
                }
            }
        }
    }

    *out_x = x; *out_y = y;
    *out_pw_mm = pw_mm; *out_ph_mm = ph_mm;
    *out_w = w; *out_h = h;
    *out_hz_mhz = hz_mhz;
    *out_scale = sc;
    *out_name = name;
    *out_desc = desc;
}

void swm_surface_send_output_enter(struct swm_surface *surf) {
    if (!surf || !surf->resource || !surf->server) return;
    struct wl_client *c = wl_resource_get_client(surf->resource);
    const char *ls_out = (surf->layer_surface && surf->layer_surface->output_name[0] != '\0')
        ? surf->layer_surface->output_name : NULL;
    struct swm_output_res *out;
    wl_list_for_each(out, &surf->server->outputs, link) {
        if (wl_resource_get_client(out->resource) != c) continue;
        if (ls_out) {
            if (out->is_primary || strcmp(out->output_name, ls_out) != 0) continue;
        } else if (!out->is_primary) {
            continue;
        }
        wl_surface_send_enter(surf->resource, out->resource);
        surf->sent_output_enter = true;
    }
}

void swm_output_broadcast_scale(struct swm_server *s) {
    if (!s) return;
    struct swm_output_res *out;
    wl_list_for_each(out, &s->outputs, link) {
        int32_t x, y, pw_mm, ph_mm, w, h, hz_mhz;
        double sc;
        const char *name, *desc;
        resolve_output_res_props(s, out, &x, &y, &pw_mm, &ph_mm, &w, &h, &hz_mhz, &sc, &name, &desc);
        int32_t int_scale = (int32_t)ceil(sc);
        if (int_scale < 1) int_scale = 1;
        if (wl_resource_get_version(out->resource) >= 2) {
            wl_output_send_scale(out->resource, int_scale);
        }
    }
    /* Per xdg-output-unstable-v1 v3, emit xdg_output events BEFORE wl_output.done */
    swm_xdg_output_send_all(s, false);
    wl_list_for_each(out, &s->outputs, link) {
        if (wl_resource_get_version(out->resource) >= 2) {
            wl_output_send_done(out->resource);
        }
    }
}

void swm_output_broadcast_mode(struct swm_server *s) {
    if (!s) return;
    struct swm_output_res *out;
    wl_list_for_each(out, &s->outputs, link) {
        int32_t x, y, pw_mm, ph_mm, w, h, hz_mhz;
        double sc;
        const char *name, *desc;
        resolve_output_res_props(s, out, &x, &y, &pw_mm, &ph_mm, &w, &h, &hz_mhz, &sc, &name, &desc);
        int32_t int_scale = (int32_t)ceil(sc);
        if (int_scale < 1) int_scale = 1;
        int ver = wl_resource_get_version(out->resource);
        wl_output_send_geometry(out->resource, x, y, pw_mm, ph_mm, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                                "wls-wm", name, WL_OUTPUT_TRANSFORM_NORMAL);
        wl_output_send_mode(out->resource,
                            WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                            w, h, hz_mhz);
        if (ver >= 4 && out->is_primary && strcmp(out->output_name, name) != 0) {
            snprintf(out->output_name, sizeof(out->output_name), "%s", name);
            wl_output_send_name(out->resource, name);
            wl_output_send_description(out->resource, desc);
        }
        if (ver >= 2) {
            wl_output_send_scale(out->resource, int_scale);
        }
    }
    swm_xdg_output_send_all(s, false);
    wl_list_for_each(out, &s->outputs, link) {
        if (wl_resource_get_version(out->resource) >= 2) {
            wl_output_send_done(out->resource);
        }
    }
}

static void bind_output_common(struct wl_client *client, struct swm_server *s,
                               uint32_t version, uint32_t id,
                               bool is_primary, const char *forced_name) {
    uint32_t v = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_output_res *out = calloc(1, sizeof(*out));
    if (!out) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    out->resource = res;
    out->is_primary = is_primary;
    if (forced_name && forced_name[0] != '\0') {
        snprintf(out->output_name, sizeof(out->output_name), "%s", forced_name);
    } else {
        snprintf(out->output_name, sizeof(out->output_name), "%s", resolve_primary_output_name(s));
    }
    wl_list_insert(&s->outputs, &out->link);
    wl_resource_set_implementation(res, &output_impl, out, output_resource_destroy);

    int32_t x, y, pw_mm, ph_mm, w, h, hz_mhz;
    double sc;
    const char *name, *desc;
    resolve_output_res_props(s, out, &x, &y, &pw_mm, &ph_mm, &w, &h, &hz_mhz, &sc, &name, &desc);
    wl_output_send_geometry(res, x, y, pw_mm, ph_mm, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "wls-wm", name, WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, w, h, hz_mhz);
    if (v >= 4) {
        wl_output_send_name(res, name);
        wl_output_send_description(res, desc);
    }
    if (v >= 2) {
        int32_t int_scale = (int32_t)ceil(sc);
        if (int_scale < 1) int_scale = 1;
        wl_output_send_scale(res, int_scale);
        wl_output_send_done(res);
    }

    if (is_primary) {
        /* Notify already-mapped primary surfaces owned by this client that bound wl_output late */
        struct swm_surface *surf;
        wl_list_for_each(surf, &s->surfaces, link) {
            if (surf->has_buffer && surf->resource &&
                wl_resource_get_client(surf->resource) == client &&
                (!surf->layer_surface || surf->layer_surface->output_name[0] == '\0')) {
                wl_surface_send_enter(surf->resource, res);
                surf->sent_output_enter = true;
            }
        }
    }
}

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    bind_output_common(client, s, version, id, true, NULL);
}

static void bind_extra_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_extra_output_global *eg = data;
    if (!eg || !eg->server) return;
    bind_output_common(client, eg->server, version, id, false, eg->name);
}

void swm_outputs_sync_globals(struct swm_server *s) {
    if (!s || !s->display) return;
    const char *pname = resolve_primary_output_name(s);

    /* Remove globals for heads that are no longer enabled non-primary heads */
    for (int i = 0; i < SWM_MAX_OUTPUT_HEADS; i++) {
        struct swm_extra_output_global *eg = &s->extra_output_globals[i];
        if (!eg->active) continue;
        bool keep = false;
        if (strcmp(eg->name, pname) != 0) {
            for (int h = 0; h < s->output_head_count; h++) {
                if (s->output_heads[h].enabled && strcmp(s->output_heads[h].name, eg->name) == 0) {
                    keep = true;
                    break;
                }
            }
        }
        if (!keep) {
            if (eg->global) {
                wl_global_destroy(eg->global);
                eg->global = NULL;
            }
            eg->active = false;
            eg->name[0] = '\0';
        }
    }

    /* Create wl_output globals for any newly enabled non-primary heads */
    for (int h = 0; h < s->output_head_count; h++) {
        const struct swm_output_head *hd = &s->output_heads[h];
        if (!hd->enabled || hd->name[0] == '\0' || strcmp(hd->name, pname) == 0) continue;
        bool exists = false;
        int free_slot = -1;
        for (int i = 0; i < SWM_MAX_OUTPUT_HEADS; i++) {
            if (s->extra_output_globals[i].active) {
                if (strcmp(s->extra_output_globals[i].name, hd->name) == 0) {
                    exists = true;
                    break;
                }
            } else if (free_slot < 0) {
                free_slot = i;
            }
        }
        if (!exists && free_slot >= 0) {
            struct swm_extra_output_global *eg = &s->extra_output_globals[free_slot];
            eg->server = s;
            snprintf(eg->name, sizeof(eg->name), "%s", hd->name);
            eg->global = wl_global_create(s->display, &wl_output_interface, 4,
                                          eg, bind_extra_output);
            eg->active = (eg->global != NULL);
        }
    }
}

/* ---------- wl_seat (Keyboard & Pointer) ---------- */

static void keyboard_release(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static const struct wl_keyboard_interface keyboard_impl = {
    .release = keyboard_release,
};

static void keyboard_resource_destroy(struct wl_resource *res) {
    wl_list_remove(wl_resource_get_link(res));
}

static struct wl_resource *active_kb_surface_res(struct swm_server *s);

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *res,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t hotspot_x, int32_t hotspot_y) {
    (void)serial;
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    struct swm_server *s = sc ? sc->server : NULL;
    if (!s || !swm_seat_client_has_pointer_focus(s, client)) return;
    if (!surface) {
        swm_cursor_hide(s);
        return;
    }
    struct swm_surface *surf = wl_resource_get_user_data(surface);
    if (!surf) return;
    if (swm_surface_has_role(surf)) {
        wl_resource_post_error(res, WL_POINTER_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }
    swm_cursor_set_surface(s, surf, hotspot_x, hotspot_y);
}

static void pointer_release(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release,
};

static void pointer_resource_destroy(struct wl_resource *res) {
    wl_list_remove(wl_resource_get_link(res));
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    struct wl_resource *ptr = wl_resource_create(client, &wl_pointer_interface,
                                                 wl_resource_get_version(res), id);
    if (!ptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_init(wl_resource_get_link(ptr));
    if (sc) {
        wl_list_insert(&sc->pointers, wl_resource_get_link(ptr));
    }
    wl_resource_set_implementation(ptr, &pointer_impl, sc, pointer_resource_destroy);
}

static void seat_get_keyboard_impl(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    struct swm_server *s = sc ? sc->server : NULL;
    struct wl_resource *kbd = wl_resource_create(client, &wl_keyboard_interface,
                                                 wl_resource_get_version(res), id);
    if (!kbd) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_init(wl_resource_get_link(kbd));
    if (sc) {
        wl_list_insert(&sc->keyboards, wl_resource_get_link(kbd));
    }
    wl_resource_set_implementation(kbd, &keyboard_impl, sc, keyboard_resource_destroy);

    if (s && s->xkb_keymap_fd >= 0) {
        wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                s->xkb_keymap_fd, s->xkb_keymap_size);
    }
    if (wl_resource_get_version(kbd) >= 4) {
        int rate = (s && s->config.repeat_rate > 0) ? s->config.repeat_rate : 35;
        int delay = (s && s->config.repeat_delay > 0) ? s->config.repeat_delay : 250;
        wl_keyboard_send_repeat_info(kbd, rate, delay);
    }
    /* If this client owns the currently focused surface, deliver enter immediately */
    struct wl_resource *foc_res = s ? active_kb_surface_res(s) : NULL;
    if (foc_res && wl_resource_get_client(foc_res) == client) {
        struct wl_array keys;
        wl_array_init(&keys);
        uint32_t serial = wl_display_next_serial(s->display);
        wl_keyboard_send_enter(kbd, serial, foc_res, &keys);
        wl_keyboard_send_modifiers(kbd, serial, s->mods_depressed, s->mods_latched,
                                   s->mods_locked, s->mods_group);
        wl_array_release(&keys);
    }
}

static void touch_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_touch_interface touch_impl = {
    .release = touch_release,
};

static void seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    /* Create an inert wl_touch resource so clients calling get_touch + release never trigger INVALID_OBJECT */
    struct wl_resource *tr = wl_resource_create(client, &wl_touch_interface,
                                                wl_resource_get_version(res), id);
    if (!tr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(tr, &touch_impl, NULL, NULL);
}
static void seat_release(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard_impl,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

static void seat_resource_destroy(struct wl_resource *res) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    if (!sc) return;
    struct wl_resource *r, *tmp;
    wl_resource_for_each_safe(r, tmp, &sc->keyboards) {
        wl_resource_set_user_data(r, NULL);
        wl_list_remove(wl_resource_get_link(r));
        wl_list_init(wl_resource_get_link(r));
    }
    wl_resource_for_each_safe(r, tmp, &sc->pointers) {
        wl_resource_set_user_data(r, NULL);
        wl_list_remove(wl_resource_get_link(r));
        wl_list_init(wl_resource_get_link(r));
    }
    wl_list_remove(&sc->link);
    free(sc);
}

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 8 ? version : 8;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_seat_client *sc = calloc(1, sizeof(*sc));
    if (!sc) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    sc->server = s;
    sc->seat = res;
    wl_list_init(&sc->keyboards);
    wl_list_init(&sc->pointers);
    wl_list_insert(&s->seat_clients, &sc->link);
    wl_resource_set_implementation(res, &seat_impl, sc, seat_resource_destroy);

    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= 2) {
        wl_seat_send_name(res, "seat0");
    }
}

static struct wl_resource *active_kb_surface_res(struct swm_server *s) {
    if (s->session_lock_active) {
        struct swm_surface *ls = swm_lock_active_surface(s);
        return ls ? ls->resource : NULL;
    }
    if (s->layer_kb_focus && s->layer_kb_focus->surface) {
        return s->layer_kb_focus->surface->resource;
    }
    if (s->keyboard_focus && s->keyboard_focus->surface) {
        return s->keyboard_focus->surface->resource;
    }
    return NULL;
}

static void send_kb_enter_surface(struct swm_server *s, struct wl_resource *surf_res) {
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_array keys;
    wl_array_init(&keys);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c) {
            struct wl_resource *kbd;
            wl_resource_for_each(kbd, &sc->keyboards) {
                wl_keyboard_send_enter(kbd, serial, surf_res, &keys);
                wl_keyboard_send_modifiers(kbd, serial, s->mods_depressed,
                                           s->mods_latched, s->mods_locked, s->mods_group);
            }
        }
    }
    wl_array_release(&keys);
}

static void send_kb_leave_surface(struct swm_server *s, struct wl_resource *surf_res) {
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c) {
            struct wl_resource *kbd;
            wl_resource_for_each(kbd, &sc->keyboards) {
                wl_keyboard_send_leave(kbd, serial, surf_res);
            }
        }
    }
}

void swm_seat_leave_lock_surface(struct swm_server *s) {
    if (!s || !s->session_lock_active) return;
    if (s->lock_kb_entered) {
        struct swm_surface *ls = swm_lock_active_surface(s);
        if (ls && ls->resource) {
            send_kb_leave_surface(s, ls->resource);
        }
        s->lock_kb_entered = false;
    }
}

void swm_seat_sync_lock_focus(struct swm_server *s, bool locked) {
    if (!s) return;
    if (locked) {
        swm_seat_clear_pointer_focus(s);
        if (!s->lock_kb_left) {
            if (s->layer_kb_focus && s->layer_kb_focus->surface) {
                send_kb_leave_surface(s, s->layer_kb_focus->surface->resource);
            } else if (s->keyboard_focus && s->keyboard_focus->surface) {
                send_kb_leave_surface(s, s->keyboard_focus->surface->resource);
            }
            s->lock_kb_left = true;
        }
        struct wl_resource *lock_res = active_kb_surface_res(s);
        if (lock_res && !s->lock_kb_entered) {
            send_kb_enter_surface(s, lock_res);
            s->lock_kb_entered = true;
        }
    } else {
        if (s->lock_kb_entered) {
            struct swm_surface *ls = s->lock_surface ? swm_lock_active_surface(s) : NULL;
            if (ls && ls->resource) {
                send_kb_leave_surface(s, ls->resource);
            }
            s->lock_kb_entered = false;
        }
        s->lock_kb_left = false;
        struct wl_resource *res = active_kb_surface_res(s);
        if (res) {
            send_kb_enter_surface(s, res);
            swm_data_send_selection(s, wl_resource_get_client(res));
            swm_primary_send_selection(s, wl_resource_get_client(res));
            swm_text_input_set_focus(s, wl_resource_get_user_data(res));
        } else {
            swm_text_input_set_focus(s, NULL);
        }
    }
}

void swm_seat_set_layer_keyboard_focus(struct swm_server *s, struct swm_layer_surface *ls) {
    if (s->layer_kb_focus == ls) return;
    if (s->session_lock_active) {
        s->layer_kb_focus = ls;
        return;
    }

    struct wl_resource *old_res = active_kb_surface_res(s);
    s->layer_kb_focus = ls;
    struct wl_resource *new_res = active_kb_surface_res(s);

    if (old_res != new_res) {
        send_kb_leave_surface(s, old_res);
        send_kb_enter_surface(s, new_res);
        if (new_res) {
            swm_data_send_selection(s, wl_resource_get_client(new_res));
            swm_primary_send_selection(s, wl_resource_get_client(new_res));
            swm_text_input_set_focus(s, wl_resource_get_user_data(new_res));
        } else {
            swm_text_input_set_focus(s, NULL);
        }
    }
    swm_schedule_redraw(s);
}

void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view) {
    if (view && !view->mapped) {
        view = NULL;
    }
    struct swm_view *prev = s->keyboard_focus;
    if (prev == view) {
        if (view && view->urgent) {
            view->urgent = false;
            swm_ipc_mark_dirty(s);
            swm_schedule_redraw(s);
        }
        return;
    }

    if (prev && prev->mapped && (prev->column || prev->floating)) {
        s->prev_keyboard_focus = prev;
    } else if (s->prev_keyboard_focus == view) {
        s->prev_keyboard_focus = NULL;
    }

    if (view && view->urgent) {
        view->urgent = false;
    }

    if (s->session_lock_active) {
        s->keyboard_focus = view;
        swm_ipc_mark_dirty(s);
        return;
    }
    if (!s->layer_kb_focus && prev && prev->surface) {
        send_kb_leave_surface(s, prev->surface->resource);
    }

    s->keyboard_focus = view;

    if (prev) swm_view_configure(prev);
    if (view) swm_view_configure(view);

    if (!s->layer_kb_focus && view && view->surface) {
        send_kb_enter_surface(s, view->surface->resource);
        swm_data_send_selection(s, wl_resource_get_client(view->surface->resource));
        swm_primary_send_selection(s, wl_resource_get_client(view->surface->resource));
        swm_text_input_set_focus(s, view->surface);
    } else if (!s->layer_kb_focus) {
        swm_text_input_set_focus(s, NULL);
    }
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
}

void swm_seat_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state) {
    if (!s->session_lock_active && swm_text_input_send_key(s, time_ms, key, state)) {
        return;
    }
    struct wl_resource *surf_res = active_kb_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c) {
            struct wl_resource *kbd;
            wl_resource_for_each(kbd, &sc->keyboards) {
                wl_keyboard_send_key(kbd, serial, time_ms, key, state);
            }
        }
    }
}

void swm_seat_send_modifiers(struct swm_server *s) {
    if (!s->session_lock_active && swm_text_input_send_modifiers(s)) {
        return;
    }
    struct wl_resource *surf_res = active_kb_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c) {
            struct wl_resource *kbd;
            wl_resource_for_each(kbd, &sc->keyboards) {
                wl_keyboard_send_modifiers(kbd, serial,
                                           s->mods_depressed, s->mods_latched,
                                           s->mods_locked, s->mods_group);
            }
        }
    }
}

void swm_seat_reset_modifiers(struct swm_server *s) {
    if (!s) return;
    if (s->xkb_state) {
        xkb_state_update_mask(s->xkb_state, 0, 0, s->mods_locked, 0, 0, s->mods_group);
    }
    s->mods_depressed = 0;
    s->mods_latched = 0;
    swm_seat_send_modifiers(s);
}

bool swm_seat_switch_kb_layout(struct swm_server *s) {
    if (!s || !s->xkb_keymap || !s->xkb_state) return false;
    xkb_layout_index_t nlayouts = xkb_keymap_num_layouts(s->xkb_keymap);
    if (nlayouts <= 1) return false;
    s->mods_group = (s->mods_group + 1u) % nlayouts;
    xkb_state_update_mask(s->xkb_state, s->mods_depressed, s->mods_latched,
                          s->mods_locked, 0, 0, s->mods_group);
    swm_text_input_broadcast_keymap(s);
    swm_seat_send_modifiers(s);
    swm_ipc_mark_dirty(s);
    return true;
}

static struct wl_resource *active_ptr_surface_res(struct swm_server *s) {
    if (s->session_lock_active) {
        struct swm_surface *ls = swm_lock_active_surface(s);
        return (ls && swm_lock_surface_mapped(s)) ? ls->resource : NULL;
    }
    if (s->popup_ptr_focus && s->popup_ptr_focus->surface) {
        return s->popup_ptr_focus->surface->resource;
    }
    if (s->layer_ptr_focus && s->layer_ptr_focus->surface) {
        return s->layer_ptr_focus->surface->resource;
    }
    if (s->pointer_focus && s->pointer_focus->surface) {
        return s->pointer_focus->surface->resource;
    }
    return NULL;
}

struct wl_resource *swm_seat_active_ptr_surface_res(struct swm_server *s) {
    if (!s) return NULL;
    return active_ptr_surface_res(s);
}

bool swm_seat_client_has_keyboard_focus(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return false;
    struct wl_resource *res = active_kb_surface_res(s);
    return res && wl_resource_get_client(res) == client;
}

bool swm_seat_client_has_pointer_focus(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return false;
    struct wl_resource *res = active_ptr_surface_res(s);
    return res && wl_resource_get_client(res) == client;
}

struct swm_surface *swm_seat_surface_at(struct swm_server *s, double x, double y,
                                        double *out_sx, double *out_sy) {
    if (!s || s->session_lock_active) return NULL;
    double sx = 0.0, sy = 0.0;
    struct swm_popup *pop = swm_popup_at(s, x, y, &sx, &sy);
    if (pop && pop->surface) {
        if (out_sx) *out_sx = sx;
        if (out_sy) *out_sy = sy;
        return pop->surface;
    }
    struct swm_layer_surface *ls = swm_layer_surface_at(s, x, y, &sx, &sy);
    if (!ls || ls->layer < 2) {
        double vsx = 0.0, vsy = 0.0;
        struct swm_view *view = swm_layout_view_at(&s->layout, x, y, &vsx, &vsy);
        if (view && view->surface) {
            if (out_sx) *out_sx = vsx;
            if (out_sy) *out_sy = vsy;
            return view->surface;
        }
    }
    if (ls && ls->surface) {
        if (out_sx) *out_sx = sx;
        if (out_sy) *out_sy = sy;
        return ls->surface;
    }
    return NULL;
}

void swm_seat_clear_pointer_focus(struct swm_server *s) {
    if (!s) return;
    struct wl_resource *old_res = NULL;
    if (s->popup_ptr_focus && s->popup_ptr_focus->surface) {
        old_res = s->popup_ptr_focus->surface->resource;
    } else if (s->layer_ptr_focus && s->layer_ptr_focus->surface) {
        old_res = s->layer_ptr_focus->surface->resource;
    } else if (s->pointer_focus && s->pointer_focus->surface) {
        old_res = s->pointer_focus->surface->resource;
    }
    s->popup_ptr_focus = NULL;
    s->layer_ptr_focus = NULL;
    s->pointer_focus = NULL;
    if (old_res && s->display) {
        struct wl_client *old_c = wl_resource_get_client(old_res);
        uint32_t serial = wl_display_next_serial(s->display);
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == old_c) {
                struct wl_resource *ptr;
                wl_resource_for_each(ptr, &sc->pointers) {
                    wl_pointer_send_leave(ptr, serial, old_res);
                    if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                }
            }
        }
    }
}

void swm_seat_pointer_motion(struct swm_server *s, uint32_t time_ms, double x, double y) {
    swm_idle_notify_activity(s);
    s->pointer_x = x;
    s->pointer_y = y;

    if (swm_dnd_is_active(s)) {
        swm_dnd_motion(s, time_ms, x, y);
        if (s->dnd_icon) {
            swm_schedule_redraw(s);
        }
        return;
    }

    /* Interactive Mod+Right-Drag / xdg_toplevel.resize (edge-aware + min/max size clamped) */
    if (s->drag_view && s->drag_mode == SWM_DRAG_RESIZE) {
        struct swm_view *dv = s->drag_view;
        uint32_t edges = s->drag_edges;
        double dx = x - s->drag_start_x;
        double dy = y - s->drag_start_y;
        bool resize_left   = (edges & 4u) != 0;
        bool resize_right  = (edges & 8u) != 0 || (!resize_left && edges == 0);
        bool resize_top    = (edges & 1u) != 0;
        bool resize_bottom = (edges & 2u) != 0 || (!resize_top && edges == 0);

        double nw = s->drag_start_w;
        double nh = s->drag_start_h;
        if (resize_left)        nw = s->drag_start_w - dx;
        else if (resize_right)  nw = s->drag_start_w + dx;
        if (resize_top)         nh = s->drag_start_h - dy;
        else if (resize_bottom) nh = s->drag_start_h + dy;

        if (dv->min_w > 0 && nw < (double)dv->min_w) nw = (double)dv->min_w;
        if (dv->max_w > 0 && nw > (double)dv->max_w) nw = (double)dv->max_w;
        if (dv->min_h > 0 && nh < (double)dv->min_h) nh = (double)dv->min_h;
        if (dv->max_h > 0 && nh > (double)dv->max_h) nh = (double)dv->max_h;

        swm_layout_resize_view(&s->layout, dv, nw, nh);
        if (dv->floating) {
            if (resize_left) {
                dv->x = swm_snap_px(s->drag_start_view_x + (s->drag_start_w - dv->w), s->layout.scale);
            }
            if (resize_top) {
                dv->y = swm_snap_px(s->drag_start_view_y + (s->drag_start_h - dv->h), s->layout.scale);
            }
        }
        s->configure_pending = true;
        swm_schedule_redraw(s);
        return;
    }

    /* Interactive Mod+Left-Drag move for floating windows (keep >= 48px reachable) */
    if (s->drag_view && s->drag_mode == SWM_DRAG_MOVE && s->drag_view->floating) {
        double nx = x - s->drag_off_x;
        double ny = y - s->drag_off_y;
        if (nx < 48.0 - s->drag_view->w) nx = 48.0 - s->drag_view->w;
        if (nx > s->layout.viewport_w - 48.0) nx = s->layout.viewport_w - 48.0;
        if (ny < 0.0) ny = 0.0;
        if (ny > s->layout.viewport_h - 48.0) ny = s->layout.viewport_h - 48.0;
        s->drag_view->x = swm_snap_px(nx, s->layout.scale);
        s->drag_view->y = swm_snap_px(ny, s->layout.scale);
        swm_schedule_redraw(s);
        return;
    }

    double sx = 0.0, sy = 0.0;
    struct swm_popup *pop_hit = NULL;
    struct swm_layer_surface *ls_hit = NULL;
    struct swm_view *view_hit = NULL;

    if (s->session_lock_active) {
        sx = x;
        sy = y;
    } else {
        pop_hit = swm_popup_at(s, x, y, &sx, &sy);
        if (!pop_hit) {
            ls_hit = swm_layer_surface_at(s, x, y, &sx, &sy);
            /* Layer surfaces in TOP (2) and OVERLAY (3) sit above windows */
            if (!ls_hit || ls_hit->layer < 2) {
                double vsx = 0.0, vsy = 0.0;
                view_hit = swm_layout_view_at(&s->layout, x, y, &vsx, &vsy);
                if (view_hit) {
                    ls_hit = NULL;
                    sx = vsx;
                    sy = vsy;
                }
            }
        }
    }

    struct wl_resource *old_res = active_ptr_surface_res(s);
    s->popup_ptr_focus = pop_hit;
    s->layer_ptr_focus = ls_hit;
    s->pointer_focus = view_hit;
    struct wl_resource *new_res = active_ptr_surface_res(s);

    if (old_res != new_res) {
        struct wl_client *old_c = old_res ? wl_resource_get_client(old_res) : NULL;
        struct wl_client *new_c = new_res ? wl_resource_get_client(new_res) : NULL;
        if (old_res) {
            uint32_t serial = wl_display_next_serial(s->display);
            struct swm_seat_client *sc;
            wl_list_for_each(sc, &s->seat_clients, link) {
                if (wl_resource_get_client(sc->seat) == old_c) {
                    struct wl_resource *ptr;
                    wl_resource_for_each(ptr, &sc->pointers) {
                        wl_pointer_send_leave(ptr, serial, old_res);
                        if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                    }
                }
            }
        }
        /* Restore default arrow when leaving onto background or switching to a different client */
        if (!new_c || old_c != new_c) {
            swm_cursor_set_shape(s, 1 /* default */);
        }
        if (new_res) {
            uint32_t serial = wl_display_next_serial(s->display);
            wl_fixed_t fx = wl_fixed_from_double(sx);
            wl_fixed_t fy = wl_fixed_from_double(sy);
            struct swm_seat_client *sc;
            wl_list_for_each(sc, &s->seat_clients, link) {
                if (wl_resource_get_client(sc->seat) == new_c) {
                    struct wl_resource *ptr;
                    wl_resource_for_each(ptr, &sc->pointers) {
                        wl_pointer_send_enter(ptr, serial, new_res, fx, fy);
                        if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                    }
                }
            }
        }
    } else if (new_res) {
        struct wl_client *new_c = wl_resource_get_client(new_res);
        wl_fixed_t fx = wl_fixed_from_double(sx);
        wl_fixed_t fy = wl_fixed_from_double(sy);
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == new_c) {
                struct wl_resource *ptr;
                wl_resource_for_each(ptr, &sc->pointers) {
                    wl_pointer_send_motion(ptr, time_ms, fx, fy);
                    if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                }
            }
        }
    }

    if (s->config.focus_follows_mouse &&
        !s->session_lock_active &&
        !s->layout.overview_active &&
        !s->layer_kb_focus &&
        view_hit && view_hit != s->keyboard_focus && !pop_hit && !ls_hit) {
        swm_layout_focus_view(&s->layout, view_hit);
        swm_seat_set_keyboard_focus(s, view_hit);
    }
}

void swm_seat_pointer_button(struct swm_server *s, uint32_t time_ms,
                             uint32_t button, uint32_t state) {
    swm_idle_notify_activity(s);
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        s->pressed_buttons++;
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        if (s->pressed_buttons > 0) s->pressed_buttons--;
    }
    if (swm_dnd_is_active(s)) {
        if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
            swm_dnd_drop(s);
        }
        return;
    }
    if (state == WL_POINTER_BUTTON_STATE_RELEASED && s->drag_view) {
        bool was_resize = (s->drag_mode == SWM_DRAG_RESIZE);
        s->drag_view = NULL;
        s->drag_mode = SWM_DRAG_NONE;
        if (was_resize || s->configure_pending) {
            s->configure_pending = false;
            swm_configure_all_views(s);
            swm_schedule_redraw(s);
        }
        return;
    }
    if (s->session_lock_active) {
        struct wl_resource *ptr_res = active_ptr_surface_res(s);
        if (ptr_res) {
            struct wl_client *ptr_c = wl_resource_get_client(ptr_res);
            uint32_t serial = wl_display_next_serial(s->display);
            struct swm_seat_client *sc;
            wl_list_for_each(sc, &s->seat_clients, link) {
                if (wl_resource_get_client(sc->seat) == ptr_c) {
                    struct wl_resource *ptr;
                    wl_resource_for_each(ptr, &sc->pointers) {
                        wl_pointer_send_button(ptr, serial, time_ms, button, state);
                        if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                    }
                }
            }
        }
        return;
    }
    if (s->layout.overview_active) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (s->pointer_focus) {
                struct swm_workspace *prev_ws = s->layout.active_ws;
                swm_layout_focus_view(&s->layout, s->pointer_focus);
                if (s->layout.active_ws != prev_ws) {
                    swm_configure_all_views(s);
                }
                swm_seat_set_keyboard_focus(s, s->pointer_focus);
            }
            swm_layout_set_overview(&s->layout, false);
            swm_schedule_redraw(s);
        }
        return;
    }
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (!s->popup_ptr_focus && !wl_list_empty(&s->popups)) {
            swm_popups_dismiss_all(s);
        }
        if (s->popup_ptr_focus) {
            /* Click inside active popup: forward directly without stealing focus */
        } else if (s->layer_ptr_focus) {
            if (s->layer_ptr_focus->kb_interactivity != 0) {
                swm_seat_set_layer_keyboard_focus(s, s->layer_ptr_focus);
            }
        } else if (s->pointer_focus) {
            if (s->layer_kb_focus && s->layer_kb_focus->kb_interactivity != 1) {
                swm_seat_set_layer_keyboard_focus(s, NULL);
            }
            struct swm_workspace *prev_ws = s->layout.active_ws;
            swm_layout_focus_view(&s->layout, s->pointer_focus);
            if (s->layout.active_ws != prev_ws) {
                swm_configure_all_views(s);
            }
            swm_seat_set_keyboard_focus(s, s->pointer_focus);
        }
    }
    struct wl_resource *ptr_res = active_ptr_surface_res(s);
    if (ptr_res) {
        struct wl_client *ptr_c = wl_resource_get_client(ptr_res);
        uint32_t serial = wl_display_next_serial(s->display);
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            s->last_ptr_button_serial = serial;
        }
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == ptr_c) {
                struct wl_resource *ptr;
                wl_resource_for_each(ptr, &sc->pointers) {
                    wl_pointer_send_button(ptr, serial, time_ms, button, state);
                    if (wl_resource_get_version(ptr) >= 5) wl_pointer_send_frame(ptr);
                }
            }
        }
    }
}

void swm_seat_pointer_axis_ex(struct swm_server *s, uint32_t time_ms, uint32_t axis,
                              double value, uint32_t source, int32_t value120, bool is_stop) {
    swm_idle_notify_activity(s);
    struct wl_resource *ptr_res = active_ptr_surface_res(s);
    if (!ptr_res) return;
    struct wl_client *ptr_c = wl_resource_get_client(ptr_res);
    wl_fixed_t fv = wl_fixed_from_double(value);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == ptr_c) {
            struct wl_resource *ptr;
            wl_resource_for_each(ptr, &sc->pointers) {
                int ver = wl_resource_get_version(ptr);
                if (ver >= 5) {
                    wl_pointer_send_axis_source(ptr, source);
                }
                if (is_stop) {
                    if (ver >= 5) {
                        wl_pointer_send_axis_stop(ptr, time_ms, axis);
                    }
                } else {
                    if (source == WL_POINTER_AXIS_SOURCE_WHEEL && value120 != 0) {
                        if (ver >= 8) {
                            wl_pointer_send_axis_value120(ptr, axis, value120);
                        } else if (ver >= 5) {
                            int32_t disc = value120 / 120;
                            if (disc == 0) disc = value120 > 0 ? 1 : -1;
                            wl_pointer_send_axis_discrete(ptr, axis, disc);
                        }
                    }
                    wl_pointer_send_axis(ptr, time_ms, axis, fv);
                }
                if (ver >= 5) {
                    wl_pointer_send_frame(ptr);
                }
            }
        }
    }
}

void swm_seat_pointer_axis(struct swm_server *s, uint32_t time_ms,
                           uint32_t axis, double value) {
    swm_seat_pointer_axis_ex(s, time_ms, axis, value,
                             WL_POINTER_AXIS_SOURCE_WHEEL, 0, false);
}

/* ---------- XKB Keymap Setup ---------- */

static bool compile_xkb_keymap(struct xkb_context *ctx, const struct swm_config *cfg,
                               struct xkb_keymap **out_km, struct xkb_state **out_st,
                               int *out_fd, uint32_t *out_size) {
    struct xkb_rule_names names = { 0 };
    if (cfg) {
        names.layout  = (cfg->xkb_layout  && cfg->xkb_layout[0])  ? cfg->xkb_layout  : NULL;
        names.variant = (cfg->xkb_variant && cfg->xkb_variant[0]) ? cfg->xkb_variant : NULL;
        names.options = (cfg->xkb_options && cfg->xkb_options[0]) ? cfg->xkb_options : NULL;
    }

    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km && (names.layout || names.variant || names.options)) {
        swm_log(SWM_LOG_WARN, "wls-wm",
                "invalid XKB config (layout='%s' variant='%s' options='%s'); "
                "falling back to system default",
                names.layout ? names.layout : "",
                names.variant ? names.variant : "",
                names.options ? names.options : "");
        km = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    if (!km) return false;

    struct xkb_state *st = xkb_state_new(km);
    if (!st) {
        xkb_keymap_unref(km);
        return false;
    }

    char *keymap_str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!keymap_str) {
        xkb_state_unref(st);
        xkb_keymap_unref(km);
        return false;
    }

    size_t len = strlen(keymap_str) + 1;
    int fd = memfd_create("wls-wm-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        free(keymap_str);
        xkb_state_unref(st);
        xkb_keymap_unref(km);
        return false;
    }
    if (ftruncate(fd, (off_t)len) < 0 || write(fd, keymap_str, len) != (ssize_t)len) {
        close(fd);
        free(keymap_str);
        xkb_state_unref(st);
        xkb_keymap_unref(km);
        return false;
    }
    /* Seal keymap memfd read-only so untrusted clients cannot mutate or truncate it */
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    free(keymap_str);

    *out_km = km;
    *out_st = st;
    *out_fd = fd;
    *out_size = (uint32_t)len;
    return true;
}

static bool init_xkb(struct swm_server *s) {
    s->xkb_keymap_fd = -1;
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!s->xkb_ctx) return false;

    return compile_xkb_keymap(s->xkb_ctx, &s->config,
                              &s->xkb_keymap, &s->xkb_state,
                              &s->xkb_keymap_fd, &s->xkb_keymap_size);
}

bool swm_seat_reload_xkb(struct swm_server *s) {
    if (!s || !s->xkb_ctx) return false;

    struct xkb_keymap *new_km = NULL;
    struct xkb_state *new_st = NULL;
    int new_fd = -1;
    uint32_t new_size = 0;

    if (!compile_xkb_keymap(s->xkb_ctx, &s->config, &new_km, &new_st, &new_fd, &new_size)) {
        return false;
    }

    if (s->xkb_keymap_fd >= 0) close(s->xkb_keymap_fd);
    if (s->xkb_state) xkb_state_unref(s->xkb_state);
    if (s->xkb_keymap) xkb_keymap_unref(s->xkb_keymap);

    s->xkb_keymap = new_km;
    s->xkb_state = new_st;
    s->xkb_keymap_fd = new_fd;
    s->xkb_keymap_size = new_size;
    s->mods_depressed = 0;
    s->mods_latched = 0;
    s->mods_locked = 0;
    s->mods_group = 0;

    int rate = s->config.repeat_rate > 0 ? s->config.repeat_rate : 35;
    int delay = s->config.repeat_delay > 0 ? s->config.repeat_delay : 250;

    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        struct wl_resource *kbd;
        wl_resource_for_each(kbd, &sc->keyboards) {
            wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                    s->xkb_keymap_fd, s->xkb_keymap_size);
            if (wl_resource_get_version(kbd) >= 4) {
                wl_keyboard_send_repeat_info(kbd, rate, delay);
            }
        }
    }
    swm_text_input_broadcast_keymap(s);
    swm_seat_send_modifiers(s);
    swm_ipc_mark_dirty(s);
    return true;
}

bool swm_wl_core_init(struct swm_server *s) {
    wl_list_init(&s->surfaces);
    wl_list_init(&s->seat_clients);
    wl_list_init(&s->outputs);
    swm_cursor_init(s);

    if (!init_xkb(s)) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to initialize XKB keymap");
        return false;
    }

    /* wl_display_init_shm already advertises ARGB8888 and XRGB8888 */
    if (wl_display_init_shm(s->display) < 0) {
        return false;
    }

    s->compositor_global = wl_global_create(s->display, &wl_compositor_interface, 4,
                                            s, bind_compositor);
    s->subcompositor_global = wl_global_create(s->display, &wl_subcompositor_interface, 1,
                                               s, bind_subcompositor);
    s->output_global = wl_global_create(s->display, &wl_output_interface, 4, s, bind_output);
    s->seat_global = wl_global_create(s->display, &wl_seat_interface, 8, s, bind_seat);

    return s->compositor_global && s->subcompositor_global &&
           s->output_global && s->seat_global;
}

void swm_wl_core_finish(struct swm_server *s) {
    for (int i = 0; i < SWM_MAX_OUTPUT_HEADS; i++) {
        if (s->extra_output_globals[i].global) {
            wl_global_destroy(s->extra_output_globals[i].global);
            s->extra_output_globals[i].global = NULL;
        }
        s->extra_output_globals[i].active = false;
    }
    if (s->xkb_keymap_fd >= 0) close(s->xkb_keymap_fd);
    if (s->xkb_state) xkb_state_unref(s->xkb_state);
    if (s->xkb_keymap) xkb_keymap_unref(s->xkb_keymap);
    if (s->xkb_ctx) xkb_context_unref(s->xkb_ctx);
}
