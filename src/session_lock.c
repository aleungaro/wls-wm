#include "server.h"
#include "ext-session-lock-v1-server-protocol.h"

#include <stdlib.h>

struct swm_lock_surface {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *resource;
    uint32_t last_cfg_w;
    uint32_t last_cfg_h;
    bool configured;
    bool mapped;
};

struct swm_surface *swm_lock_active_surface(const struct swm_server *s) {
    if (!s || !s->session_lock_active || !s->lock_surface) return NULL;
    return s->lock_surface->surface;
}

bool swm_lock_surface_mapped(const struct swm_server *s) {
    return s && s->session_lock_active && s->lock_surface &&
           s->lock_surface->mapped && s->lock_surface->surface;
}

static void lock_surface_configure(struct swm_lock_surface *ls) {
    if (!ls || !ls->resource || !ls->server) return;
    uint32_t w = ls->server->layout.viewport_w > 0.0 ? (uint32_t)ls->server->layout.viewport_w : 1280u;
    uint32_t h = ls->server->layout.viewport_h > 0.0 ? (uint32_t)ls->server->layout.viewport_h : 720u;
    if (ls->configured && ls->last_cfg_w == w && ls->last_cfg_h == h) return;
    uint32_t serial = wl_display_next_serial(ls->server->display);
    ls->configured = true;
    ls->last_cfg_w = w;
    ls->last_cfg_h = h;
    ext_session_lock_surface_v1_send_configure(ls->resource, serial, w, h);
}

void swm_lock_surface_reconfigure(struct swm_server *s) {
    if (!s || !s->session_lock_active || !s->lock_surface) return;
    lock_surface_configure(s->lock_surface);
}

void swm_lock_surface_on_wl_destroy(struct swm_lock_surface *ls) {
    if (!ls) return;
    ls->surface = NULL;
    ls->mapped = false;
    if (ls->server) {
        swm_schedule_redraw(ls->server);
    }
}

void swm_lock_surface_commit(struct swm_lock_surface *ls) {
    if (!ls || !ls->server || !ls->surface) return;
    if (!ls->configured) {
        wl_resource_post_error(ls->resource,
                               EXT_SESSION_LOCK_SURFACE_V1_ERROR_COMMIT_BEFORE_FIRST_CONFIGURE,
                               "lock surface committed before configure");
        return;
    }
    if (!ls->surface->has_buffer) {
        wl_resource_post_error(ls->resource,
                               EXT_SESSION_LOCK_SURFACE_V1_ERROR_NULL_BUFFER,
                               "lock surface committed with null buffer");
        return;
    }
    bool first_map = !ls->mapped;
    ls->mapped = true;
    if (first_map) {
        swm_seat_sync_lock_focus(ls->server, true);
    }
    swm_schedule_redraw(ls->server);
}

static void lock_surface_resource_destroy(struct wl_resource *res) {
    struct swm_lock_surface *ls = wl_resource_get_user_data(res);
    if (!ls) return;
    struct swm_server *s = ls->server;
    if (ls->surface && ls->surface->lock_surface == ls) {
        ls->surface->lock_surface = NULL;
    }
    if (s && s->lock_surface == ls) {
        s->lock_surface = NULL;
    }
    free(ls);
    if (s) swm_schedule_redraw(s);
}

static void lock_surf_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void lock_surf_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c; (void)r; (void)serial;
}

static const struct ext_session_lock_surface_v1_interface lock_surf_impl = {
    .destroy = lock_surf_destroy,
    .ack_configure = lock_surf_ack_configure,
};

static void lock_release_server(struct swm_server *s, struct wl_resource *lock_res) {
    if (!s || s->session_lock_res != lock_res) return;
    /* Send wl_keyboard.leave to the lock surface before clearing session_lock_active */
    swm_seat_leave_lock_surface(s);
    s->session_lock_active = false;
    s->session_lock_res = NULL;
    swm_seat_sync_lock_focus(s, false);
    swm_data_control_on_lock_change(s, false);
    swm_text_input_on_lock_change(s, false);
    swm_configure_all_views(s);
    swm_idle_sync_inhibitors(s);
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
}

static void lock_resource_destroy(struct wl_resource *res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    if (s && s->session_lock_res == res) {
        /* Per ext-session-lock-v1: if the lock client crashes, disconnects, or calls
         * invalid .destroy, remain locked (blank screen, input blocked). Only
         * lock_unlock_and_destroy() may unlock the session. */
        s->session_lock_res = NULL;
        swm_schedule_redraw(s);
    }
}

static void lock_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_server *s = wl_resource_get_user_data(r);
    if (s && s->session_lock_active && s->session_lock_res == r) {
        wl_resource_post_error(r, EXT_SESSION_LOCK_V1_ERROR_INVALID_DESTROY,
                               "cannot destroy active session lock without unlock_and_destroy");
        return;
    }
    wl_resource_destroy(r);
}

static void lock_get_lock_surface(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *surface_res,
                                  struct wl_resource *output_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = surface_res ? wl_resource_get_user_data(surface_res) : NULL;
    (void)output_res;

    if (!s || !s->session_lock_active || s->session_lock_res != res) {
        struct wl_resource *lr = wl_resource_create(client, &ext_session_lock_surface_v1_interface, 1, id);
        if (!lr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(lr, &lock_surf_impl, NULL, NULL);
        return;
    }

    if (!surf || swm_surface_has_role(surf)) {
        wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }
    if (s->lock_surface != NULL) {
        wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT,
                               "output already has a lock surface");
        return;
    }

    struct swm_lock_surface *ls = calloc(1, sizeof(*ls));
    if (!ls) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *lr = wl_resource_create(client, &ext_session_lock_surface_v1_interface, 1, id);
    if (!lr) {
        free(ls);
        wl_client_post_no_memory(client);
        return;
    }
    ls->server = s;
    ls->surface = surf;
    ls->resource = lr;
    surf->lock_surface = ls;
    s->lock_surface = ls;
    wl_resource_set_implementation(lr, &lock_surf_impl, ls, lock_surface_resource_destroy);
    lock_surface_configure(ls);
}

static void lock_unlock_and_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_server *s = wl_resource_get_user_data(r);
    if (!s || !s->session_lock_active || s->session_lock_res != r) {
        wl_resource_post_error(r, EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK,
                               "session is not locked by this object");
        return;
    }
    lock_release_server(s, r);
    wl_resource_destroy(r);
}

static const struct ext_session_lock_v1_interface session_lock_impl = {
    .destroy = lock_destroy,
    .get_lock_surface = lock_get_lock_surface,
    .unlock_and_destroy = lock_unlock_and_destroy,
};

static void lock_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void lock_mgr_lock(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *lr = wl_resource_create(client, &ext_session_lock_v1_interface, 1, id);
    if (!lr) {
        wl_client_post_no_memory(client);
        return;
    }
    if (s->session_lock_active && s->session_lock_res != NULL) {
        wl_resource_set_implementation(lr, &session_lock_impl, NULL, NULL);
        ext_session_lock_v1_send_finished(lr);
        return;
    }
    s->session_lock_active = true;
    s->session_lock_res = lr;
    s->show_hotkeys = false;
    s->drag_view = NULL;
    s->drag_mode = SWM_DRAG_NONE;
    swm_dnd_cancel(s);
    s->active_edge = SWM_EDGE_NONE;
    s->edge_fired = false;
    if (s->edge_timer) {
        wl_event_source_timer_update(s->edge_timer, 0);
    }
    if (s->layout.overview_active) {
        swm_layout_set_overview(&s->layout, false);
    }
    swm_popups_dismiss_all(s);
    swm_screencopy_fail_all(s);
    swm_data_control_on_lock_change(s, true);
    swm_text_input_on_lock_change(s, true);
    swm_pointer_gesture_swipe_end(s, swm_now_ms(), true);
    swm_pointer_gesture_pinch_end(s, swm_now_ms(), true);
    swm_pointer_gesture_hold_end(s, swm_now_ms(), true);
    swm_seat_sync_lock_focus(s, true);
    swm_configure_all_views(s);
    swm_idle_sync_inhibitors(s);
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);

    wl_resource_set_implementation(lr, &session_lock_impl, s, lock_resource_destroy);
    ext_session_lock_v1_send_locked(lr);
}

static const struct ext_session_lock_manager_v1_interface lock_mgr_impl = {
    .destroy = lock_mgr_destroy,
    .lock = lock_mgr_lock,
};

static void bind_session_lock(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &ext_session_lock_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &lock_mgr_impl, data, NULL);
}

bool swm_session_lock_init(struct swm_server *s) {
    s->session_lock_global = wl_global_create(s->display, &ext_session_lock_manager_v1_interface, 1,
                                              s, bind_session_lock);
    return s->session_lock_global != NULL;
}
