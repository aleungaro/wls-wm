#define _GNU_SOURCE
#include "server.h"

#include <errno.h>
#include <fcntl.h>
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

/* ---------- Minimal wl_subsurface / wl_subcompositor stub ---------- */

static void subsurface_destroy(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}
static void subsurface_set_position(struct wl_client *client, struct wl_resource *res,
                                    int32_t x, int32_t y) {}
static void subsurface_place_above(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling) {}
static void subsurface_place_below(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling) {}
static void subsurface_set_sync(struct wl_client *client, struct wl_resource *res) {}
static void subsurface_set_desync(struct wl_client *client, struct wl_resource *res) {}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static void subcompositor_destroy(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
                                         uint32_t id, struct wl_resource *surface,
                                         struct wl_resource *parent) {
    struct wl_resource *sub = wl_resource_create(client, &wl_subsurface_interface,
                                                 wl_resource_get_version(res), id);
    if (!sub) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(sub, &subsurface_impl, NULL, NULL);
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

    if (surf->view) {
        surf->view->surface = NULL;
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
        } else if (!surf->vk_tex_owned) {
            surf->vk_tex = NULL;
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
                if (s->vk) {
                    swm_vk_import_dmabuf(s->vk, surf, dma);
                }
            }
        }
        surf->buffer_dirty = false;
    }

    /* Handle xdg_toplevel lifecycle */
    if (surf->view && surf->view->xdg_toplevel) {
        struct swm_view *view = surf->view;
        if (!view->configured) {
            /* Initial commit without buffer: place in layout and send initial configure */
            if (!view->column) {
                swm_layout_add_view(&s->layout, view);
            }
            view->configured = true;
            swm_view_configure(view);
        } else if (surf->current_buffer && !view->mapped) {
            view->mapped = true;
            fprintf(stderr, "[scrollwm] mapped view (%dx%d, title=%s)\n",
                    surf->width, surf->height, view->title ? view->title : "(untitled)");
            if (!view->column) {
                swm_layout_add_view(&s->layout, view);
            }
            swm_view_configure(view);
            swm_seat_set_keyboard_focus(s, view);
        } else if (!surf->current_buffer && view->mapped) {
            view->mapped = false;
            swm_layout_remove_view(&s->layout, view);
            swm_configure_all_views(s);
            swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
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

static void output_release(struct wl_client *client, struct wl_resource *res) {
    wl_resource_destroy(res);
}

static const struct wl_output_interface output_impl = {
    .release = output_release,
};

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &output_impl, s, NULL);

    int32_t w = (int32_t)s->layout.viewport_w;
    int32_t h = (int32_t)s->layout.viewport_h;
    wl_output_send_geometry(res, 0, 0, 340, 190, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "scrollwm", "nested-vk", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, w, h, 60000);
    if (v >= 2) {
        wl_output_send_scale(res, (int32_t)(s->layout.scale >= 1.0 ? s->layout.scale : 1.0));
        wl_output_send_done(res);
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

static struct swm_seat_client *find_seat_for_client(struct swm_server *s,
                                                    struct wl_client *client) {
    struct swm_seat_client *sc;
    wl_list_for_each(sc, &s->seat_clients, link) {
        if (wl_resource_get_client(sc->seat) == client) {
            return sc;
        }
    }
    return NULL;
}

void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view) {
    struct swm_view *prev = s->keyboard_focus;
    if (prev == view) {
        return;
    }

    if (prev && prev->surface) {
        struct wl_client *c = wl_resource_get_client(prev->surface->resource);
        struct swm_seat_client *sc = find_seat_for_client(s, c);
        if (sc && sc->keyboard) {
            wl_keyboard_send_leave(sc->keyboard, wl_display_next_serial(s->display),
                                   prev->surface->resource);
        }
    }

    s->keyboard_focus = view;

    if (prev) swm_view_configure(prev);
    if (view) swm_view_configure(view);

    if (view && view->surface) {
        struct wl_client *c = wl_resource_get_client(view->surface->resource);
        struct swm_seat_client *sc = find_seat_for_client(s, c);
        if (sc && sc->keyboard) {
            struct wl_array keys;
            wl_array_init(&keys);
            uint32_t serial = wl_display_next_serial(s->display);
            wl_keyboard_send_enter(sc->keyboard, serial, view->surface->resource, &keys);
            wl_keyboard_send_modifiers(sc->keyboard, serial, s->mods_depressed,
                                       s->mods_latched, s->mods_locked, s->mods_group);
            wl_array_release(&keys);
        }
    }
    swm_schedule_redraw(s);
}

void swm_seat_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state) {
    if (!s->keyboard_focus || !s->keyboard_focus->surface) return;
    struct wl_client *c = wl_resource_get_client(s->keyboard_focus->surface->resource);
    struct swm_seat_client *sc = find_seat_for_client(s, c);
    if (sc && sc->keyboard) {
        wl_keyboard_send_key(sc->keyboard, wl_display_next_serial(s->display),
                             time_ms, key, state);
    }
}

void swm_seat_send_modifiers(struct swm_server *s) {
    if (!s->keyboard_focus || !s->keyboard_focus->surface) return;
    struct wl_client *c = wl_resource_get_client(s->keyboard_focus->surface->resource);
    struct swm_seat_client *sc = find_seat_for_client(s, c);
    if (sc && sc->keyboard) {
        wl_keyboard_send_modifiers(sc->keyboard, wl_display_next_serial(s->display),
                                   s->mods_depressed, s->mods_latched,
                                   s->mods_locked, s->mods_group);
    }
}

void swm_seat_pointer_motion(struct swm_server *s, uint32_t time_ms, double x, double y) {
    s->pointer_x = x;
    s->pointer_y = y;

    double sx = 0.0, sy = 0.0;
    struct swm_view *hit = swm_layout_view_at(&s->layout, x, y, &sx, &sy);

    if (hit != s->pointer_focus) {
        if (s->pointer_focus && s->pointer_focus->surface) {
            struct wl_client *c = wl_resource_get_client(s->pointer_focus->surface->resource);
            struct swm_seat_client *sc = find_seat_for_client(s, c);
            if (sc && sc->pointer) {
                wl_pointer_send_leave(sc->pointer, wl_display_next_serial(s->display),
                                      s->pointer_focus->surface->resource);
                if (wl_resource_get_version(sc->pointer) >= 5) {
                    wl_pointer_send_frame(sc->pointer);
                }
            }
        }
        s->pointer_focus = hit;
        if (hit && hit->surface) {
            struct wl_client *c = wl_resource_get_client(hit->surface->resource);
            struct swm_seat_client *sc = find_seat_for_client(s, c);
            if (sc && sc->pointer) {
                wl_pointer_send_enter(sc->pointer, wl_display_next_serial(s->display),
                                      hit->surface->resource,
                                      wl_fixed_from_double(sx), wl_fixed_from_double(sy));
                if (wl_resource_get_version(sc->pointer) >= 5) {
                    wl_pointer_send_frame(sc->pointer);
                }
            }
        }
        return;
    }

    if (hit && hit->surface) {
        struct wl_client *c = wl_resource_get_client(hit->surface->resource);
        struct swm_seat_client *sc = find_seat_for_client(s, c);
        if (sc && sc->pointer) {
            wl_pointer_send_motion(sc->pointer, time_ms,
                                   wl_fixed_from_double(sx), wl_fixed_from_double(sy));
            if (wl_resource_get_version(sc->pointer) >= 5) {
                wl_pointer_send_frame(sc->pointer);
            }
        }
    }
}

void swm_seat_pointer_button(struct swm_server *s, uint32_t time_ms,
                             uint32_t button, uint32_t state) {
    if (s->layout.overview_active) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (s->pointer_focus) {
                swm_layout_focus_view(&s->layout, s->pointer_focus);
                swm_seat_set_keyboard_focus(s, s->pointer_focus);
            }
            swm_layout_set_overview(&s->layout, false);
            swm_schedule_redraw(s);
        }
        return; /* Swallow click used to pick window from Scale Overview */
    }
    if (state == WL_POINTER_BUTTON_STATE_PRESSED && s->pointer_focus) {
        /* Click-to-focus + smoothly glide clicked column into view */
        swm_layout_focus_view(&s->layout, s->pointer_focus);
        swm_seat_set_keyboard_focus(s, s->pointer_focus);
    }
    if (s->pointer_focus && s->pointer_focus->surface) {
        struct wl_client *c = wl_resource_get_client(s->pointer_focus->surface->resource);
        struct swm_seat_client *sc = find_seat_for_client(s, c);
        if (sc && sc->pointer) {
            wl_pointer_send_button(sc->pointer, wl_display_next_serial(s->display),
                                   time_ms, button, state);
            if (wl_resource_get_version(sc->pointer) >= 5) {
                wl_pointer_send_frame(sc->pointer);
            }
        }
    }
}

void swm_seat_pointer_axis(struct swm_server *s, uint32_t time_ms,
                           uint32_t axis, double value) {
    if (s->pointer_focus && s->pointer_focus->surface) {
        struct wl_client *c = wl_resource_get_client(s->pointer_focus->surface->resource);
        struct swm_seat_client *sc = find_seat_for_client(s, c);
        if (sc && sc->pointer) {
            wl_pointer_send_axis(sc->pointer, time_ms, axis, wl_fixed_from_double(value));
            if (wl_resource_get_version(sc->pointer) >= 5) {
                wl_pointer_send_frame(sc->pointer);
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

    if (wl_display_init_shm(s->display) < 0) {
        return false;
    }
    wl_display_add_shm_format(s->display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(s->display, WL_SHM_FORMAT_XRGB8888);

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
