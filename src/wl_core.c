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

/* ---------- Minimal wl_region stub ---------- */

static void region_destroy(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}
static void region_add(struct wl_client *client, struct wl_resource *res,
                       int32_t x, int32_t y, int32_t w, int32_t h) {}
static void region_subtract(struct wl_client *client, struct wl_resource *res,
                            int32_t x, int32_t y, int32_t w, int32_t h) {}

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

static bool surface_is_ancestor(const struct swm_surface *ancestor, const struct swm_surface *node) {
    int guard = 0;
    for (const struct swm_surface *cur = node; cur && guard < 32; cur = cur->parent, guard++) {
        if (cur == ancestor) return true;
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
        surface_is_ancestor(surf, parent)) {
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
    if (surf->layer_surface) {
        surf->layer_surface->surface = NULL;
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

static void surface_damage(struct wl_client *client, struct wl_resource *res,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    surf->pending_damaged = true;
}

static void surface_damage_buffer(struct wl_client *client, struct wl_resource *res,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    surf->pending_damaged = true;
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
                                      struct wl_resource *region) {}
static void surface_set_input_region(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *region) {}
static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res,
                                         int32_t transform) {}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res,
                                     int32_t scale) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (scale > 0) {
        surf->buffer_scale = scale;
    }
}

static void surface_commit(struct wl_client *client, struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    struct swm_server *s = surf->server;

    wl_list_insert_list(surf->frame_cbs.prev, &surf->pending_frame_cbs);
    wl_list_init(&surf->pending_frame_cbs);

    if (surf->has_pending_buffer) {
        struct wl_resource *next_buf = surf->pending_buffer;
        detach_pending_buffer(surf);

        if (surf->current_buffer && surf->current_buffer != next_buf) {
            wl_buffer_send_release(surf->current_buffer);
        }
        detach_current_buffer(surf);

        surf->current_buffer = next_buf;
        if (next_buf) {
            wl_resource_add_destroy_listener(next_buf, &surf->current_buf_destroy);
            surf->has_buffer = true;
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
    } else if (surf->pending_damaged) {
        surf->buffer_dirty = true;
    }
    surf->pending_damaged = false;

    /* Upload / import committed buffer into Vulkan texture */
    if (surf->current_buffer && surf->buffer_dirty) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->current_buffer);
        if (shm) {
            wl_shm_buffer_begin_access(shm);
            int32_t w = wl_shm_buffer_get_width(shm);
            int32_t h = wl_shm_buffer_get_height(shm);
            int32_t stride = wl_shm_buffer_get_stride(shm);
            uint32_t fmt = wl_shm_buffer_get_format(shm);
            void *data = wl_shm_buffer_get_data(shm);

            bool valid_fmt = (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888);
            bool valid_dim = (w > 0 && h > 0 && w <= SWM_MAX_BUFFER_DIM &&
                              h <= SWM_MAX_BUFFER_DIM && stride > 0 &&
                              (uint64_t)stride >= (uint64_t)w * (uint64_t)4);

            if (valid_fmt && valid_dim && data) {
                surf->width = w;
                surf->height = h;
                surf->is_opaque = (fmt == WL_SHM_FORMAT_XRGB8888);
                surf->is_y_inverted = false;

                if (s->vk) {
                    swm_vk_upload_shm(s->vk, surf, data, (uint32_t)w, (uint32_t)h,
                                      (uint32_t)stride, fmt);
                }
            }
            wl_shm_buffer_end_access(shm);
            /* SHM was copied into GPU staging memory; safe to release immediately */
            if (surf->current_buffer) {
                wl_buffer_send_release(surf->current_buffer);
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
        }
        surf->buffer_dirty = false;
    }

    /* Latch pending subsurface positions for self and direct children */
    if (surf->sub_pos_dirty) {
        surf->sub_x = surf->pending_sub_x;
        surf->sub_y = surf->pending_sub_y;
        surf->sub_pos_dirty = false;
    }
    struct swm_surface *sub;
    wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
        if (sub->sub_pos_dirty) {
            sub->sub_x = sub->pending_sub_x;
            sub->sub_y = sub->pending_sub_y;
            sub->sub_pos_dirty = false;
        }
    }

    /* Notify wl_surface.enter(wl_output) once when first buffer commits */
    if (surf->has_buffer && !surf->sent_output_enter) {
        swm_surface_send_output_enter(surf);
    }

    /* Handle wlr-layer-shell surface lifecycle */
    if (surf->layer_surface) {
        swm_layer_surface_commit(surf->layer_surface);
    }

    /* Handle xdg_popup lifecycle */
    if (surf->popup) {
        swm_popup_commit(surf->popup);
    }

    /* Handle xdg_toplevel lifecycle */
    if (surf->view && surf->view->xdg_toplevel) {
        struct swm_view *view = surf->view;
        if (!view->configured) {
            /* Initial commit without buffer: place in layout and send initial configure */
            if (!view->column && !view->floating) {
                swm_layout_add_view(&s->layout, view);
            }
            swm_layout_apply_view_rules(&s->layout, &s->config, view);
            view->configured = true;
            swm_view_configure(view);
        } else if (surf->has_buffer && !view->mapped) {
            view->mapped = true;
            fprintf(stderr, "[scrollwm] mapped view (%dx%d, app_id=%s, title=%s)\n",
                    surf->width, surf->height,
                    view->app_id ? view->app_id : "",
                    view->title ? view->title : "(untitled)");
            if (!view->column && !view->floating) {
                swm_layout_add_view(&s->layout, view);
            }
            /* Re-check Remember rules now that title/app_id are guaranteed set */
            swm_layout_apply_view_rules(&s->layout, &s->config, view);
            swm_configure_all_views(s);
            swm_seat_set_keyboard_focus(s, view);
            swm_ipc_mark_dirty(s);
        } else if (!surf->has_buffer && view->mapped) {
            view->mapped = false;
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

    swm_schedule_redraw(s);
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
    struct wl_resource *reg = wl_resource_create(client, &wl_region_interface,
                                                 wl_resource_get_version(res), id);
    if (!reg) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(reg, &region_impl, NULL, NULL);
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

void swm_surface_send_output_enter(struct swm_surface *surf) {
    if (!surf || !surf->resource || !surf->server) return;
    struct wl_client *c = wl_resource_get_client(surf->resource);
    struct swm_output_res *out;
    wl_list_for_each(out, &surf->server->outputs, link) {
        if (wl_resource_get_client(out->resource) == c) {
            wl_surface_send_enter(surf->resource, out->resource);
            surf->sent_output_enter = true;
        }
    }
}

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 3 ? version : 3;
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
    wl_list_insert(&s->outputs, &out->link);
    wl_resource_set_implementation(res, &output_impl, out, output_resource_destroy);

    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int32_t w = (int32_t)llround(s->layout.viewport_w * sc);
    int32_t h = (int32_t)llround(s->layout.viewport_h * sc);
    int32_t hz_mhz = (s->config.output_hz > 0 ? s->config.output_hz : 60) * 1000;
    wl_output_send_geometry(res, 0, 0, 340, 190, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "scrollwm", "nested-vk", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, w, h, hz_mhz);
    if (v >= 2) {
        int32_t int_scale = (int32_t)ceil(sc);
        if (int_scale < 1) int_scale = 1;
        wl_output_send_scale(res, int_scale);
        wl_output_send_done(res);
    }

    /* Notify already-mapped surfaces owned by this client that bound wl_output late */
    struct swm_surface *surf;
    wl_list_for_each(surf, &s->surfaces, link) {
        if (surf->has_buffer && surf->resource &&
            wl_resource_get_client(surf->resource) == client) {
            wl_surface_send_enter(surf->resource, res);
            surf->sent_output_enter = true;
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
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    if (sc && sc->keyboard == res) {
        sc->keyboard = NULL;
    }
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *res,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t hotspot_x, int32_t hotspot_y) {}

static void pointer_release(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release,
};

static void pointer_resource_destroy(struct wl_resource *res) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    if (sc && sc->pointer == res) {
        sc->pointer = NULL;
    }
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    struct wl_resource *ptr = wl_resource_create(client, &wl_pointer_interface,
                                                 wl_resource_get_version(res), id);
    if (!ptr) {
        wl_client_post_no_memory(client);
        return;
    }
    sc->pointer = ptr;
    wl_resource_set_implementation(ptr, &pointer_impl, sc, pointer_resource_destroy);
}

/* Helper to find server from seat client */
static struct swm_server *g_server_ref = NULL;

static void seat_get_keyboard_impl(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_seat_client *sc = wl_resource_get_user_data(res);
    struct swm_server *s = g_server_ref;
    struct wl_resource *kbd = wl_resource_create(client, &wl_keyboard_interface,
                                                 wl_resource_get_version(res), id);
    if (!kbd) {
        wl_client_post_no_memory(client);
        return;
    }
    sc->keyboard = kbd;
    wl_resource_set_implementation(kbd, &keyboard_impl, sc, keyboard_resource_destroy);

    if (s && s->xkb_keymap_fd >= 0) {
        wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                s->xkb_keymap_fd, s->xkb_keymap_size);
    }
    if (wl_resource_get_version(kbd) >= 4) {
        wl_keyboard_send_repeat_info(kbd, 35, 250);
    }
    /* If this client owns the currently focused view, deliver enter immediately */
    if (s && s->keyboard_focus && s->keyboard_focus->surface &&
        wl_resource_get_client(s->keyboard_focus->surface->resource) == client) {
        struct wl_array keys;
        wl_array_init(&keys);
        uint32_t serial = wl_display_next_serial(s->display);
        wl_keyboard_send_enter(kbd, serial, s->keyboard_focus->surface->resource, &keys);
        wl_keyboard_send_modifiers(kbd, serial, s->mods_depressed, s->mods_latched,
                                   s->mods_locked, s->mods_group);
        wl_array_release(&keys);
    }
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {}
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
    if (sc->keyboard) wl_resource_set_user_data(sc->keyboard, NULL);
    if (sc->pointer) wl_resource_set_user_data(sc->pointer, NULL);
    wl_list_remove(&sc->link);
    free(sc);
}

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 5 ? version : 5;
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
    sc->seat = res;
    wl_list_insert(&s->seat_clients, &sc->link);
    wl_resource_set_implementation(res, &seat_impl, sc, seat_resource_destroy);

    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= 2) {
        wl_seat_send_name(res, "seat0");
    }
}

static struct wl_resource *active_kb_surface_res(struct swm_server *s) {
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
        if (wl_resource_get_client(sc->seat) == c && sc->keyboard) {
            wl_keyboard_send_enter(sc->keyboard, serial, surf_res, &keys);
            wl_keyboard_send_modifiers(sc->keyboard, serial, s->mods_depressed,
                                       s->mods_latched, s->mods_locked, s->mods_group);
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
        if (wl_resource_get_client(sc->seat) == c && sc->keyboard) {
            wl_keyboard_send_leave(sc->keyboard, serial, surf_res);
        }
    }
}

void swm_seat_set_layer_keyboard_focus(struct swm_server *s, struct swm_layer_surface *ls) {
    if (s->layer_kb_focus == ls) return;

    struct wl_resource *old_res = active_kb_surface_res(s);
    s->layer_kb_focus = ls;
    struct wl_resource *new_res = active_kb_surface_res(s);

    if (old_res != new_res) {
        send_kb_leave_surface(s, old_res);
        send_kb_enter_surface(s, new_res);
        if (new_res) {
            swm_data_send_selection(s, wl_resource_get_client(new_res));
        }
    }
    swm_schedule_redraw(s);
}

void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view) {
    struct swm_view *prev = s->keyboard_focus;
    if (prev == view) {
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
    }
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
}

void swm_seat_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state) {
    struct wl_resource *surf_res = active_kb_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c && sc->keyboard) {
            wl_keyboard_send_key(sc->keyboard, serial, time_ms, key, state);
        }
    }
}

void swm_seat_send_modifiers(struct swm_server *s) {
    struct wl_resource *surf_res = active_kb_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == c && sc->keyboard) {
            wl_keyboard_send_modifiers(sc->keyboard, serial,
                                       s->mods_depressed, s->mods_latched,
                                       s->mods_locked, s->mods_group);
        }
    }
}

static struct wl_resource *active_ptr_surface_res(struct swm_server *s) {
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

void swm_seat_pointer_motion(struct swm_server *s, uint32_t time_ms, double x, double y) {
    s->pointer_x = x;
    s->pointer_y = y;

    /* Interactive Mod+Right-Drag resize (coalesced to VBlank via configure_pending) */
    if (s->drag_view && s->drag_mode == SWM_DRAG_RESIZE) {
        double nw = s->drag_start_w + (x - s->drag_start_x);
        double nh = s->drag_start_h + (y - s->drag_start_y);
        swm_layout_resize_view(&s->layout, s->drag_view, nw, nh);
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
    struct swm_popup *pop_hit = swm_popup_at(s, x, y, &sx, &sy);
    struct swm_layer_surface *ls_hit = NULL;
    struct swm_view *view_hit = NULL;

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

    struct wl_resource *old_res = active_ptr_surface_res(s);
    s->popup_ptr_focus = pop_hit;
    s->layer_ptr_focus = ls_hit;
    s->pointer_focus = view_hit;
    struct wl_resource *new_res = active_ptr_surface_res(s);

    if (old_res != new_res) {
        if (old_res) {
            struct wl_client *old_c = wl_resource_get_client(old_res);
            uint32_t serial = wl_display_next_serial(s->display);
            struct swm_seat_client *sc;
            wl_list_for_each(sc, &s->seat_clients, link) {
                if (wl_resource_get_client(sc->seat) == old_c && sc->pointer) {
                    wl_pointer_send_leave(sc->pointer, serial, old_res);
                    if (wl_resource_get_version(sc->pointer) >= 5) wl_pointer_send_frame(sc->pointer);
                }
            }
        }
        if (new_res) {
            struct wl_client *new_c = wl_resource_get_client(new_res);
            uint32_t serial = wl_display_next_serial(s->display);
            wl_fixed_t fx = wl_fixed_from_double(sx);
            wl_fixed_t fy = wl_fixed_from_double(sy);
            struct swm_seat_client *sc;
            wl_list_for_each(sc, &s->seat_clients, link) {
                if (wl_resource_get_client(sc->seat) == new_c && sc->pointer) {
                    wl_pointer_send_enter(sc->pointer, serial, new_res, fx, fy);
                    if (wl_resource_get_version(sc->pointer) >= 5) wl_pointer_send_frame(sc->pointer);
                }
            }
        }
        return;
    }

    if (new_res) {
        struct wl_client *new_c = wl_resource_get_client(new_res);
        wl_fixed_t fx = wl_fixed_from_double(sx);
        wl_fixed_t fy = wl_fixed_from_double(sy);
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == new_c && sc->pointer) {
                wl_pointer_send_motion(sc->pointer, time_ms, fx, fy);
                if (wl_resource_get_version(sc->pointer) >= 5) wl_pointer_send_frame(sc->pointer);
            }
        }
    }
}

void swm_seat_pointer_button(struct swm_server *s, uint32_t time_ms,
                             uint32_t button, uint32_t state) {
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
    if (s->layout.overview_active) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (s->pointer_focus) {
                swm_layout_focus_view(&s->layout, s->pointer_focus);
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
            swm_layout_focus_view(&s->layout, s->pointer_focus);
            swm_seat_set_keyboard_focus(s, s->pointer_focus);
        }
    }
    struct wl_resource *ptr_res = active_ptr_surface_res(s);
    if (ptr_res) {
        struct wl_client *ptr_c = wl_resource_get_client(ptr_res);
        uint32_t serial = wl_display_next_serial(s->display);
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == ptr_c && sc->pointer) {
                wl_pointer_send_button(sc->pointer, serial, time_ms, button, state);
                if (wl_resource_get_version(sc->pointer) >= 5) wl_pointer_send_frame(sc->pointer);
            }
        }
    }
}

void swm_seat_pointer_axis(struct swm_server *s, uint32_t time_ms,
                           uint32_t axis, double value) {
    struct wl_resource *ptr_res = active_ptr_surface_res(s);
    if (ptr_res) {
        struct wl_client *ptr_c = wl_resource_get_client(ptr_res);
        wl_fixed_t fv = wl_fixed_from_double(value);
        struct swm_seat_client *sc;
        wl_list_for_each(sc, &s->seat_clients, link) {
            if (wl_resource_get_client(sc->seat) == ptr_c && sc->pointer) {
                wl_pointer_send_axis(sc->pointer, time_ms, axis, fv);
                if (wl_resource_get_version(sc->pointer) >= 5) wl_pointer_send_frame(sc->pointer);
            }
        }
    }
}

/* ---------- XKB Keymap Setup ---------- */

static bool init_xkb(struct swm_server *s) {
    s->xkb_keymap_fd = -1;
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!s->xkb_ctx) return false;

    s->xkb_keymap = xkb_keymap_new_from_names(s->xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!s->xkb_keymap) return false;

    s->xkb_state = xkb_state_new(s->xkb_keymap);
    if (!s->xkb_state) return false;

    char *keymap_str = xkb_keymap_get_as_string(s->xkb_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!keymap_str) return false;

    size_t len = strlen(keymap_str) + 1;
    int fd = memfd_create("scrollwm-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        free(keymap_str);
        return false;
    }
    if (ftruncate(fd, (off_t)len) < 0 || write(fd, keymap_str, len) != (ssize_t)len) {
        close(fd);
        free(keymap_str);
        return false;
    }
    /* Seal keymap memfd read-only so untrusted clients cannot mutate or truncate it */
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    free(keymap_str);
    s->xkb_keymap_fd = fd;
    s->xkb_keymap_size = (uint32_t)len;
    return true;
}

bool swm_wl_core_init(struct swm_server *s) {
    g_server_ref = s;
    wl_list_init(&s->surfaces);
    wl_list_init(&s->seat_clients);
    wl_list_init(&s->outputs);

    if (!init_xkb(s)) {
        fprintf(stderr, "[scrollwm] failed to initialize XKB keymap\n");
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
    s->output_global = wl_global_create(s->display, &wl_output_interface, 3, s, bind_output);
    s->seat_global = wl_global_create(s->display, &wl_seat_interface, 5, s, bind_seat);

    return s->compositor_global && s->subcompositor_global &&
           s->output_global && s->seat_global;
}

void swm_wl_core_finish(struct swm_server *s) {
    if (s->xkb_keymap_fd >= 0) close(s->xkb_keymap_fd);
    if (s->xkb_state) xkb_state_unref(s->xkb_state);
    if (s->xkb_keymap) xkb_keymap_unref(s->xkb_keymap);
    if (s->xkb_ctx) xkb_context_unref(s->xkb_ctx);
}
