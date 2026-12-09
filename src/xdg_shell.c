#include "server.h"
#include "xdg-shell-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"

#include <stdlib.h>
#include <string.h>

/* ---------- xdg_positioner (minimal stub) ---------- */

static void pos_destroy(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {}
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r,
                                int32_t x, int32_t y, int32_t w, int32_t h) {}
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) {}
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) {}
static void pos_set_constraint_adj(struct wl_client *c, struct wl_resource *r, uint32_t adj) {}
static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = pos_destroy,
    .set_size = pos_set_size,
    .set_anchor_rect = pos_set_anchor_rect,
    .set_anchor = pos_set_anchor,
    .set_gravity = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint_adj,
    .set_offset = pos_set_offset,
};

/* ---------- xdg_popup (minimal stub) ---------- */

static void popup_destroy(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static void popup_grab(struct wl_client *c, struct wl_resource *r,
                       struct wl_resource *seat, uint32_t serial) {}

static const struct xdg_popup_interface popup_impl = {
    .destroy = popup_destroy,
    .grab = popup_grab,
};

/* ---------- xdg_toplevel ---------- */

void swm_view_configure(struct swm_view *view) {
    if (!view || !view->xdg_toplevel || !view->xdg_surface) {
        return;
    }

    int32_t w = view->w > 0.0 ? (int32_t)view->w : 640;
    int32_t h = view->h > 0.0 ? (int32_t)view->h : 480;
    bool active = (view->server->keyboard_focus == view);
    bool is_fs = view->fullscreen;
    bool is_max = !is_fs && (view->floating
        ? view->float_maximized
        : (view->column && view->column->maximized));
    bool is_float = view->floating;

    /* Skip no-op configure broadcasts when geometry & states haven't changed */
    if (view->has_sent_cfg && view->last_cfg_w == w &&
        view->last_cfg_h == h && view->last_cfg_active == active &&
        view->last_cfg_fullscreen == is_fs && view->last_cfg_maximized == is_max &&
        view->last_cfg_floating == is_float) {
        return;
    }
    view->has_sent_cfg = true;
    view->last_cfg_w = w;
    view->last_cfg_h = h;
    view->last_cfg_active = active;
    view->last_cfg_fullscreen = is_fs;
    view->last_cfg_maximized = is_max;
    view->last_cfg_floating = is_float;

    struct wl_array states;
    wl_array_init(&states);

    uint32_t *st;
    if (active) {
        st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_ACTIVATED;
    }
    if (is_fs) {
        st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_FULLSCREEN;
    }
    if (is_max) {
        st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_MAXIMIZED;
    }
    if (!is_float && !is_fs && wl_resource_get_version(view->xdg_toplevel) >= 2) {
        const uint32_t tiled[4] = {
            XDG_TOPLEVEL_STATE_TILED_LEFT,
            XDG_TOPLEVEL_STATE_TILED_RIGHT,
            XDG_TOPLEVEL_STATE_TILED_TOP,
            XDG_TOPLEVEL_STATE_TILED_BOTTOM,
        };
        for (int i = 0; i < 4; i++) {
            st = wl_array_add(&states, sizeof(uint32_t));
            if (st) *st = tiled[i];
        }
    }

    xdg_toplevel_send_configure(view->xdg_toplevel, w, h, &states);
    wl_array_release(&states);

    uint32_t serial = wl_display_next_serial(view->server->display);
    view->last_configure_serial = serial;
    xdg_surface_send_configure(view->xdg_surface, serial);
}

void swm_view_close(struct swm_view *view) {
    if (view && view->xdg_toplevel) {
        xdg_toplevel_send_close(view->xdg_toplevel);
    }
}

static void toplevel_resource_destroy(struct wl_resource *res) {
    struct swm_view *view = wl_resource_get_user_data(res);
    if (!view) return;

    struct swm_server *s = view->server;
    if (s->pointer_focus == view) s->pointer_focus = NULL;
    if (s->keyboard_focus == view) s->keyboard_focus = NULL;
    if (s->drag_view == view) {
        s->drag_view = NULL;
        s->drag_mode = SWM_DRAG_NONE;
    }

    swm_layout_remove_view(&s->layout, view);
    swm_configure_all_views(s);
    struct swm_view *next_foc = swm_layout_focused_view(&s->layout);
    if (next_foc && s->keyboard_focus != next_foc) {
        swm_seat_set_keyboard_focus(s, next_foc);
    }

    view->xdg_toplevel = NULL;
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
}

static void toplevel_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}
static void toplevel_set_parent(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *parent) {}
static void toplevel_set_title(struct wl_client *c, struct wl_resource *r, const char *title) {
    struct swm_view *view = wl_resource_get_user_data(r);
    free(view->title);
    view->title = title ? strdup(title) : NULL;
    if (view->server) swm_ipc_mark_dirty(view->server);
}
static void toplevel_set_app_id(struct wl_client *c, struct wl_resource *r, const char *app_id) {
    struct swm_view *view = wl_resource_get_user_data(r);
    free(view->app_id);
    view->app_id = app_id ? strdup(app_id) : NULL;
    if (view->server) swm_ipc_mark_dirty(view->server);
}
static void toplevel_show_window_menu(struct wl_client *c, struct wl_resource *r,
                                      struct wl_resource *seat, uint32_t serial,
                                      int32_t x, int32_t y) {}
static void toplevel_move(struct wl_client *c, struct wl_resource *r,
                          struct wl_resource *seat, uint32_t serial) {}
static void toplevel_resize(struct wl_client *c, struct wl_resource *r,
                            struct wl_resource *seat, uint32_t serial, uint32_t edges) {}
static void toplevel_set_max_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {}
static void toplevel_set_min_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {}
static void toplevel_set_maximized(struct wl_client *c, struct wl_resource *r) {
    struct swm_view *view = wl_resource_get_user_data(r);
    (void)c;
    if (!view || !view->server) return;
    swm_layout_set_view_maximized(&view->server->layout, view, true);
    swm_configure_all_views(view->server);
    swm_ipc_mark_dirty(view->server);
    swm_schedule_redraw(view->server);
}
static void toplevel_unset_maximized(struct wl_client *c, struct wl_resource *r) {
    struct swm_view *view = wl_resource_get_user_data(r);
    (void)c;
    if (!view || !view->server) return;
    swm_layout_set_view_maximized(&view->server->layout, view, false);
    swm_configure_all_views(view->server);
    swm_ipc_mark_dirty(view->server);
    swm_schedule_redraw(view->server);
}
static void toplevel_set_fullscreen(struct wl_client *c, struct wl_resource *r,
                                    struct wl_resource *output) {
    struct swm_view *view = wl_resource_get_user_data(r);
    (void)c; (void)output;
    if (!view || !view->server) return;
    swm_layout_set_fullscreen(&view->server->layout, view, true);
    swm_configure_all_views(view->server);
    swm_ipc_mark_dirty(view->server);
    swm_schedule_redraw(view->server);
}
static void toplevel_unset_fullscreen(struct wl_client *c, struct wl_resource *r) {
    struct swm_view *view = wl_resource_get_user_data(r);
    (void)c;
    if (!view || !view->server) return;
    swm_layout_set_fullscreen(&view->server->layout, view, false);
    swm_configure_all_views(view->server);
    swm_ipc_mark_dirty(view->server);
    swm_schedule_redraw(view->server);
}
static void toplevel_set_minimized(struct wl_client *c, struct wl_resource *r) {}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max_size,
    .set_min_size = toplevel_set_min_size,
    .set_maximized = toplevel_set_maximized,
    .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

/* ---------- xdg_surface ---------- */

static void xdg_surface_resource_destroy(struct wl_resource *res) {
    struct swm_view *view = wl_resource_get_user_data(res);
    if (!view) return;

    struct swm_server *s = view->server;
    if (s->pointer_focus == view) s->pointer_focus = NULL;
    if (s->keyboard_focus == view) s->keyboard_focus = NULL;
    if (s->drag_view == view) {
        s->drag_view = NULL;
        s->drag_mode = SWM_DRAG_NONE;
    }
    if (view->column || view->floating) {
        swm_layout_remove_view(&s->layout, view);
        swm_configure_all_views(s);
        struct swm_view *next_foc = swm_layout_focused_view(&s->layout);
        if (next_foc && s->keyboard_focus != next_foc) {
            swm_seat_set_keyboard_focus(s, next_foc);
        }
    }

    /* Detach child resources if client destroyed xdg_surface out-of-order */
    if (view->xdg_toplevel) {
        wl_resource_set_user_data(view->xdg_toplevel, NULL);
        view->xdg_toplevel = NULL;
    }
    if (view->xdg_decoration) {
        wl_resource_set_user_data(view->xdg_decoration, NULL);
        view->xdg_decoration = NULL;
    }
    if (view->surface) {
        view->surface->view = NULL;
    }
    free(view->title);
    free(view->app_id);
    free(view);
}

static void xdg_surface_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res,
                                     uint32_t id) {
    struct swm_view *view = wl_resource_get_user_data(res);
    if (!view || view->xdg_toplevel) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_surface already has a toplevel role");
        return;
    }
    struct wl_resource *top = wl_resource_create(client, &xdg_toplevel_interface,
                                                 wl_resource_get_version(res), id);
    if (!top) {
        wl_client_post_no_memory(client);
        return;
    }
    view->xdg_toplevel = top;
    wl_resource_set_implementation(top, &toplevel_impl, view, toplevel_resource_destroy);
}

static void xdg_surface_get_popup(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *parent,
                                  struct wl_resource *positioner) {
    struct wl_resource *pop = wl_resource_create(client, &xdg_popup_interface,
                                                 wl_resource_get_version(res), id);
    if (!pop) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(pop, &popup_impl, NULL, NULL);
}

static void xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *res,
                                            int32_t x, int32_t y, int32_t w, int32_t h) {
    struct swm_view *view = wl_resource_get_user_data(res);
    view->geom_x = x;
    view->geom_y = y;
    view->geom_w = w;
    view->geom_h = h;
    view->has_geom = true;
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *res,
                                      uint32_t serial) {
    (void)serial;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure = xdg_surface_ack_configure,
};

/* ---------- xdg_wm_base ---------- */

static void wm_base_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void wm_base_create_positioner(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id) {
    struct wl_resource *p = wl_resource_create(client, &xdg_positioner_interface,
                                               wl_resource_get_version(res), id);
    if (!p) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(p, &positioner_impl, NULL, NULL);
}

static void wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!surf || surf->view || surf->layer_surface) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }

    struct swm_view *view = calloc(1, sizeof(*view));
    if (!view) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *xres = wl_resource_create(client, &xdg_surface_interface,
                                                  wl_resource_get_version(res), id);
    if (!xres) {
        free(view);
        wl_client_post_no_memory(client);
        return;
    }
    view->server = s;
    view->surface = surf;
    view->xdg_surface = xres;
    wl_list_init(&view->link);
    surf->view = view;

    wl_resource_set_implementation(xres, &xdg_surface_impl, view, xdg_surface_resource_destroy);
}

static void wm_base_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) {}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t v = version < 2 ? version : 2;
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &wm_base_impl, data, NULL);
}

/* ---------- xdg-decoration (Force Server-Side Decorations) ---------- */

static void deco_resource_destroy(struct wl_resource *res) {
    struct swm_view *view = wl_resource_get_user_data(res);
    if (view && view->xdg_decoration == res) {
        view->xdg_decoration = NULL;
    }
}

static void deco_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}
static void deco_set_mode(struct wl_client *c, struct wl_resource *r, uint32_t mode) {
    (void)mode;
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static void deco_unset_mode(struct wl_client *c, struct wl_resource *r) {
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_toplevel_decoration_v1_interface toplevel_deco_impl = {
    .destroy = deco_destroy,
    .set_mode = deco_set_mode,
    .unset_mode = deco_unset_mode,
};

static void deco_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void deco_mgr_get_toplevel_decoration(struct wl_client *client, struct wl_resource *res,
                                             uint32_t id, struct wl_resource *toplevel_res) {
    struct swm_view *view = wl_resource_get_user_data(toplevel_res);
    struct wl_resource *d = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, 1, id);
    if (!d) {
        wl_client_post_no_memory(client);
        return;
    }
    if (view) view->xdg_decoration = d;
    wl_resource_set_implementation(d, &toplevel_deco_impl, view, deco_resource_destroy);
    zxdg_toplevel_decoration_v1_send_configure(d, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_decoration_manager_v1_interface deco_mgr_impl = {
    .destroy = deco_mgr_destroy,
    .get_toplevel_decoration = deco_mgr_get_toplevel_decoration,
};

static void bind_decoration_mgr(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &deco_mgr_impl, data, NULL);
}

bool swm_xdg_shell_init(struct swm_server *s) {
    s->xdg_wm_base_global = wl_global_create(s->display, &xdg_wm_base_interface, 2,
                                             s, bind_wm_base);
    s->xdg_decoration_global = wl_global_create(s->display,
                                                &zxdg_decoration_manager_v1_interface, 1,
                                                s, bind_decoration_mgr);
    return s->xdg_wm_base_global && s->xdg_decoration_global;
}
