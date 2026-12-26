#include "server.h"
#include "fractional-scale-v1-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "ext-idle-notify-v1-server-protocol.h"
#include "ext-session-lock-v1-server-protocol.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include "cursor-shape-v1-server-protocol.h"
#include "xdg-activation-v1-server-protocol.h"
#include "wlr-screencopy-unstable-v1-server-protocol.h"
#include "pointer-gestures-unstable-v1-server-protocol.h"

#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

/* Minimal interface symbol required by cursor-shape-v1-protocol.c for get_tablet_tool_v2 */
const struct wl_interface zwp_tablet_tool_v2_interface = {
    "zwp_tablet_tool_v2", 1, 0, NULL, 0, NULL,
};

/* ---------- wp_fractional_scale_v1 ---------- */

static uint32_t scale_to_120(double scale) {
    double v = round(scale * 120.0);
    if (v < 60.0) v = 60.0;
    if (v > 480.0) v = 480.0;
    return (uint32_t)v;
}

static void fscale_resource_destroy(struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (surf && surf->fractional_scale_res == res) {
        surf->fractional_scale_res = NULL;
    }
}

static void fscale_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static const struct wp_fractional_scale_v1_interface fscale_impl = {
    .destroy = fscale_destroy,
};

static void fscale_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void fscale_mgr_get_fractional_scale(struct wl_client *client, struct wl_resource *res,
                                            uint32_t id, struct wl_resource *surface_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!surf || surf->fractional_scale_res) {
        wl_resource_post_error(res, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "fractional scale object already exists for surface");
        return;
    }
    struct wl_resource *fs = wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
    if (!fs) {
        wl_client_post_no_memory(client);
        return;
    }
    surf->fractional_scale_res = fs;
    wl_resource_set_implementation(fs, &fscale_impl, surf, fscale_resource_destroy);
    wp_fractional_scale_v1_send_preferred_scale(fs, scale_to_120(s->layout.scale));
}

static const struct wp_fractional_scale_manager_v1_interface fscale_mgr_impl = {
    .destroy = fscale_mgr_destroy,
    .get_fractional_scale = fscale_mgr_get_fractional_scale,
};

static void bind_fractional_scale(struct wl_client *client, void *data,
                                  uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface,
                                                 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &fscale_mgr_impl, data, NULL);
}

void swm_fractional_scale_notify_all(struct swm_server *s) {
    if (!s) return;
    uint32_t sc120 = scale_to_120(s->layout.scale);
    struct swm_surface *surf;
    wl_list_for_each(surf, &s->surfaces, link) {
        if (surf->fractional_scale_res) {
            wp_fractional_scale_v1_send_preferred_scale(surf->fractional_scale_res, sc120);
        }
    }
}

/* ---------- wp_viewporter ---------- */

static void viewport_resource_destroy(struct wl_resource *res) {
    struct swm_surface *surf = wl_resource_get_user_data(res);
    if (surf && surf->viewport_res == res) {
        surf->viewport_res = NULL;
        surf->has_vp_dst = false;
    }
}

static void viewport_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void viewport_set_source(struct wl_client *c, struct wl_resource *r,
                                wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(r);
    if (!surf) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "wl_surface was destroyed");
        return;
    }
    wl_fixed_t neg1 = wl_fixed_from_int(-1);
    bool all_unset = (x == neg1 && y == neg1 && w == neg1 && h == neg1);
    bool all_valid = (x >= 0 && y >= 0 && w > 0 && h > 0);
    if (!all_unset && !all_valid) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport source");
    }
}

static void viewport_set_destination(struct wl_client *c, struct wl_resource *r,
                                     int32_t w, int32_t h) {
    struct swm_surface *surf = wl_resource_get_user_data(r);
    if (!surf) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "wl_surface was destroyed");
        return;
    }
    if (w == -1 && h == -1) {
        surf->has_vp_dst = false;
        return;
    }
    if (w <= 0 || h <= 0 || w > SWM_MAX_BUFFER_DIM || h > SWM_MAX_BUFFER_DIM) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport destination");
        return;
    }
    surf->vp_dst_w = w;
    surf->vp_dst_h = h;
    surf->has_vp_dst = true;
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = viewport_destroy,
    .set_source = viewport_set_source,
    .set_destination = viewport_set_destination,
};

static void viewporter_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void viewporter_get_viewport(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface_res) {
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!surf || surf->viewport_res) {
        wl_resource_post_error(res, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "viewport already exists for surface");
        return;
    }
    struct wl_resource *vp = wl_resource_create(client, &wp_viewport_interface, 1, id);
    if (!vp) {
        wl_client_post_no_memory(client);
        return;
    }
    surf->viewport_res = vp;
    wl_resource_set_implementation(vp, &viewport_impl, surf, viewport_resource_destroy);
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = viewporter_destroy,
    .get_viewport = viewporter_get_viewport,
};

static void bind_viewporter(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &viewporter_impl, data, NULL);
}

/* ---------- ext_idle_notify_v1 ---------- */

#define SWM_MAX_IDLE_NOTIFS 64

struct swm_idle_notif {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_event_source *timer;
    struct wl_list link;
    uint32_t timeout_ms;
    uint64_t last_reset_ns;
    bool is_idled;
};

static int idle_timer_ms(uint32_t timeout_ms) {
    if (timeout_ms == 0) return 1;
    if (timeout_ms > (uint32_t)INT_MAX) return INT_MAX;
    return (int)timeout_ms;
}

int swm_idle_inhibited_rearm_ms(uint32_t timeout_ms) {
    int ms = idle_timer_ms(timeout_ms);
    if (ms < 5000) ms = 5000;
    return ms;
}

static int on_idle_timeout(void *data) {
    struct swm_idle_notif *n = data;
    if (!n || !n->resource) return 0;
    if (swm_idle_is_inhibited(n->server)) {
        if (n->timer) {
            wl_event_source_timer_update(n->timer, swm_idle_inhibited_rearm_ms(n->timeout_ms));
        }
        return 0;
    }
    if (!n->is_idled) {
        n->is_idled = true;
        ext_idle_notification_v1_send_idled(n->resource);
        wl_client_flush(wl_resource_get_client(n->resource));
    }
    return 0;
}

static void idle_notif_resource_destroy(struct wl_resource *res) {
    struct swm_idle_notif *n = wl_resource_get_user_data(res);
    if (!n) return;
    if (n->timer) wl_event_source_remove(n->timer);
    wl_list_remove(&n->link);
    free(n);
}

static void idle_notif_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct ext_idle_notification_v1_interface idle_notif_impl = {
    .destroy = idle_notif_destroy,
};

static void idle_notifier_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void idle_notifier_get_notif(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, uint32_t timeout,
                                    struct wl_resource *seat) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat;
    if (!s || !s->loop) return;

    int count = 0;
    struct swm_idle_notif *it;
    wl_list_for_each(it, &s->idle_notifications, link) {
        count++;
    }
    if (count >= SWM_MAX_IDLE_NOTIFS) {
        wl_client_post_no_memory(client);
        return;
    }

    struct wl_resource *nr = wl_resource_create(client, &ext_idle_notification_v1_interface, 1, id);
    if (!nr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_idle_notif *n = calloc(1, sizeof(*n));
    if (!n) {
        wl_resource_destroy(nr);
        wl_client_post_no_memory(client);
        return;
    }
    n->server = s;
    n->resource = nr;
    n->timeout_ms = timeout;
    n->last_reset_ns = swm_now_ns();
    n->timer = wl_event_loop_add_timer(s->loop, on_idle_timeout, n);
    if (!n->timer) {
        free(n);
        wl_resource_destroy(nr);
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(&s->idle_notifications, &n->link);
    wl_resource_set_implementation(nr, &idle_notif_impl, n, idle_notif_resource_destroy);
    wl_event_source_timer_update(n->timer, idle_timer_ms(timeout));
}

static const struct ext_idle_notifier_v1_interface idle_notifier_impl = {
    .destroy = idle_notifier_destroy,
    .get_idle_notification = idle_notifier_get_notif,
};

static void bind_idle_notifier(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &ext_idle_notifier_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &idle_notifier_impl, data, NULL);
}

void swm_idle_notify_activity(struct swm_server *s) {
    if (!s || wl_list_empty(&s->idle_notifications)) return;
    uint64_t now = swm_now_ns();
    struct swm_idle_notif *n;
    wl_list_for_each(n, &s->idle_notifications, link) {
        bool was_idled = n->is_idled;
        if (was_idled && n->resource) {
            n->is_idled = false;
            ext_idle_notification_v1_send_resumed(n->resource);
        }
        if (n->timer) {
            uint64_t min_interval_ns = 1000000000ULL;
            if (n->timeout_ms < 2000u) {
                uint64_t half_ms = n->timeout_ms / 2u;
                if (half_ms < 1u) half_ms = 1u;
                min_interval_ns = half_ms * 1000000ULL;
            }
            if (was_idled || now < n->last_reset_ns ||
                (now - n->last_reset_ns) >= min_interval_ns) {
                n->last_reset_ns = now;
                wl_event_source_timer_update(n->timer, idle_timer_ms(n->timeout_ms));
            }
        }
    }
}

/* ---------- ext_session_lock_v1 ---------- */

struct swm_lock_surface {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *resource;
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
    uint32_t serial = wl_display_next_serial(ls->server->display);
    ls->configured = true;
    ext_session_lock_surface_v1_send_configure(ls->resource, serial, w, h);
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
        /* Inert lock object (e.g. second client pipelining get_lock_surface before finished) */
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

/* ---------- zwp_idle_inhibit_manager_v1 ---------- */

#define SWM_MAX_IDLE_INHIBITORS 64

struct swm_idle_inhibitor {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *resource;
    struct wl_listener surface_destroy;
    struct wl_list link;
};

static void on_inhibitor_surface_destroy(struct wl_listener *listener, void *data) {
    struct swm_idle_inhibitor *inh = wl_container_of(listener, inh, surface_destroy);
    (void)data;
    wl_list_remove(&inh->surface_destroy.link);
    wl_list_init(&inh->surface_destroy.link);
    inh->surface = NULL;
}

static void inhibitor_resource_destroy(struct wl_resource *res) {
    struct swm_idle_inhibitor *inh = wl_resource_get_user_data(res);
    if (!inh) return;
    wl_list_remove(&inh->surface_destroy.link);
    wl_list_remove(&inh->link);
    free(inh);
}

static void inhibitor_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_idle_inhibitor_v1_interface idle_inhibitor_impl = {
    .destroy = inhibitor_destroy,
};

static void idle_inhibit_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void idle_inhibit_create(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!s || !surf) return;

    int count = 0;
    struct swm_idle_inhibitor *it;
    wl_list_for_each(it, &s->idle_inhibitors, link) count++;
    if (count >= SWM_MAX_IDLE_INHIBITORS) {
        wl_client_post_no_memory(client);
        return;
    }

    struct wl_resource *ir = wl_resource_create(client, &zwp_idle_inhibitor_v1_interface, 1, id);
    if (!ir) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_idle_inhibitor *inh = calloc(1, sizeof(*inh));
    if (!inh) {
        wl_resource_destroy(ir);
        wl_client_post_no_memory(client);
        return;
    }
    inh->server = s;
    inh->surface = surf;
    inh->resource = ir;
    inh->surface_destroy.notify = on_inhibitor_surface_destroy;
    wl_resource_add_destroy_listener(surface_res, &inh->surface_destroy);
    wl_list_insert(&s->idle_inhibitors, &inh->link);
    wl_resource_set_implementation(ir, &idle_inhibitor_impl, inh, inhibitor_resource_destroy);
}

static const struct zwp_idle_inhibit_manager_v1_interface idle_inhibit_mgr_impl = {
    .destroy = idle_inhibit_mgr_destroy,
    .create_inhibitor = idle_inhibit_create,
};

static void bind_idle_inhibit(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &zwp_idle_inhibit_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &idle_inhibit_mgr_impl, data, NULL);
}

bool swm_idle_is_inhibited(const struct swm_server *s) {
    if (!s || s->session_lock_active) return false;
    struct swm_idle_inhibitor *inh;
    wl_list_for_each(inh, &s->idle_inhibitors, link) {
        struct swm_surface *surf = inh->surface;
        if (!surf) continue;
        if (surf->view && surf->view->mapped) {
            const struct swm_view *v = surf->view;
            if (v->sticky) return true;
            if (v->floating) {
                if (!v->float_ws || v->float_ws == s->layout.active_ws) return true;
            } else if (v->column && v->column->ws == s->layout.active_ws) {
                return true;
            }
        }
        if (surf->layer_surface && surf->layer_surface->mapped) {
            return true;
        }
    }
    return false;
}

/* ---------- wp_cursor_shape_v1 ---------- */

static void cursor_shape_dev_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void cursor_shape_dev_set_shape(struct wl_client *c, struct wl_resource *r,
                                       uint32_t serial, uint32_t shape) {
    (void)serial;
    if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT ||
        shape > WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT) {
        wl_resource_post_error(r, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                               "invalid cursor shape %u", shape);
        return;
    }
    struct swm_server *s = wl_resource_get_user_data(r);
    if (s && swm_seat_client_has_pointer_focus(s, c)) {
        swm_cursor_set_shape(s, shape);
    }
}

static const struct wp_cursor_shape_device_v1_interface cursor_shape_dev_impl = {
    .destroy = cursor_shape_dev_destroy,
    .set_shape = cursor_shape_dev_set_shape,
};

static void cursor_shape_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void cursor_shape_mgr_get_pointer(struct wl_client *client, struct wl_resource *res,
                                         uint32_t id, struct wl_resource *pointer) {
    (void)pointer;
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *dr = wl_resource_create(client, &wp_cursor_shape_device_v1_interface, 1, id);
    if (!dr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(dr, &cursor_shape_dev_impl, s, NULL);
}

static void cursor_shape_mgr_get_tablet(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, struct wl_resource *tablet_tool) {
    (void)tablet_tool;
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *dr = wl_resource_create(client, &wp_cursor_shape_device_v1_interface, 1, id);
    if (!dr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(dr, &cursor_shape_dev_impl, s, NULL);
}

static const struct wp_cursor_shape_manager_v1_interface cursor_shape_mgr_impl = {
    .destroy = cursor_shape_mgr_destroy,
    .get_pointer = cursor_shape_mgr_get_pointer,
    .get_tablet_tool_v2 = cursor_shape_mgr_get_tablet,
};

static void bind_cursor_shape(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &cursor_shape_mgr_impl, data, NULL);
}

/* ---------- xdg_activation_v1 ---------- */

#define SWM_MAX_ACTIVATION_TOKENS 32
#define SWM_ACTIVATION_TTL_NS     (10ULL * 1000000000ULL)

struct swm_activation_token {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link; /* swm_server.activation_tokens (only when committed) */
    char token[33];
    uint64_t created_ns;
    bool committed;
    bool valid;
    bool in_list;
};

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void generate_token_hex(char out[33]) {
    uint8_t bytes[16];
    bool ok = false;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ok = (read(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
        close(fd);
    }
    if (!ok) {
        static uint64_t seq = 1;
        uint64_t a = monotonic_ns();
        uint64_t b = seq++;
        memcpy(bytes, &a, 8);
        memcpy(bytes + 8, &b, 8);
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2]     = hex[(bytes[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[bytes[i] & 0x0F];
    }
    out[32] = '\0';
}

static void prune_expired_tokens(struct swm_server *s, uint64_t now) {
    struct swm_activation_token *tok, *tmp;
    wl_list_for_each_safe(tok, tmp, &s->activation_tokens, link) {
        if (now > tok->created_ns && (now - tok->created_ns) > SWM_ACTIVATION_TTL_NS) {
            wl_list_remove(&tok->link);
            tok->in_list = false;
            if (!tok->resource) free(tok);
        }
    }
}

static void act_token_resource_destroy(struct wl_resource *res) {
    struct swm_activation_token *tok = wl_resource_get_user_data(res);
    if (!tok) return;
    tok->resource = NULL;
    if (!tok->in_list) {
        free(tok);
    }
}

static void act_token_set_serial(struct wl_client *c, struct wl_resource *r,
                                 uint32_t serial, struct wl_resource *seat) {
    (void)c; (void)r; (void)serial; (void)seat;
}

static void act_token_set_app_id(struct wl_client *c, struct wl_resource *r, const char *app_id) {
    (void)c; (void)r; (void)app_id;
}

static void act_token_set_surface(struct wl_client *c, struct wl_resource *r,
                                  struct wl_resource *surface) {
    (void)c; (void)r; (void)surface;
}

static void act_token_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_activation_token *tok = wl_resource_get_user_data(r);
    if (!tok || !tok->server) return;
    if (tok->committed) {
        wl_resource_post_error(r, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                               "activation token already committed");
        return;
    }
    struct swm_server *s = tok->server;
    uint64_t now = monotonic_ns();
    prune_expired_tokens(s, now);

    int count = 0;
    struct swm_activation_token *it;
    wl_list_for_each(it, &s->activation_tokens, link) count++;
    if (count >= SWM_MAX_ACTIVATION_TOKENS) {
        struct swm_activation_token *oldest =
            wl_container_of(s->activation_tokens.prev, oldest, link);
        wl_list_remove(&oldest->link);
        oldest->in_list = false;
        if (!oldest->resource) free(oldest);
    }

    tok->committed = true;
    tok->valid = !s->session_lock_active &&
                 (swm_seat_client_has_keyboard_focus(s, c) ||
                  swm_seat_client_has_pointer_focus(s, c));
    tok->created_ns = now;
    generate_token_hex(tok->token);
    wl_list_insert(&s->activation_tokens, &tok->link);
    tok->in_list = true;
    xdg_activation_token_v1_send_done(r, tok->token);
}

static void act_token_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct xdg_activation_token_v1_interface act_token_impl = {
    .set_serial = act_token_set_serial,
    .set_app_id = act_token_set_app_id,
    .set_surface = act_token_set_surface,
    .commit = act_token_commit,
    .destroy = act_token_destroy,
};

static void act_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void act_mgr_get_token(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *tr = wl_resource_create(client, &xdg_activation_token_v1_interface, 1, id);
    if (!tr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_activation_token *tok = calloc(1, sizeof(*tok));
    if (!tok) {
        wl_resource_destroy(tr);
        wl_client_post_no_memory(client);
        return;
    }
    tok->server = s;
    tok->resource = tr;
    wl_list_init(&tok->link);
    wl_resource_set_implementation(tr, &act_token_impl, tok, act_token_resource_destroy);
}

static void act_mgr_activate(struct wl_client *client, struct wl_resource *res,
                             const char *token_str, struct wl_resource *surface_res) {
    (void)client;
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = surface_res ? wl_resource_get_user_data(surface_res) : NULL;
    if (!s || !token_str || !surf || s->session_lock_active) return;

    uint64_t now = monotonic_ns();
    prune_expired_tokens(s, now);

    struct swm_view *view = surf->view;

    struct swm_activation_token *matched = NULL;
    struct swm_activation_token *tok;
    wl_list_for_each(tok, &s->activation_tokens, link) {
        if (strcmp(tok->token, token_str) == 0) {
            matched = tok;
            break;
        }
    }
    if (!matched) {
        if (view && view->mapped && view != s->keyboard_focus && !view->urgent) {
            view->urgent = true;
            swm_ipc_mark_dirty(s);
            swm_schedule_redraw(s);
        }
        return;
    }

    bool token_valid = matched->valid;

    /* Consume single-use token */
    wl_list_remove(&matched->link);
    matched->in_list = false;
    if (!matched->resource) free(matched);

    if (!view || !view->mapped) return;

    if (!token_valid) {
        if (view != s->keyboard_focus && !view->urgent) {
            view->urgent = true;
            swm_ipc_mark_dirty(s);
            swm_schedule_redraw(s);
        }
        return;
    }

    if (s->layout.overview_active) {
        swm_layout_set_overview(&s->layout, false);
    }
    if (!view->sticky) {
        struct swm_workspace *target_ws = view->floating
            ? view->float_ws
            : (view->column ? view->column->ws : NULL);
        if (target_ws && target_ws != s->layout.active_ws) {
            swm_layout_focus_workspace(&s->layout, target_ws->index);
        }
    }
    swm_layout_focus_view(&s->layout, view);
    swm_configure_all_views(s);
    swm_seat_set_keyboard_focus(s, view);
    swm_schedule_redraw(s);
}

static const struct xdg_activation_v1_interface act_mgr_impl = {
    .destroy = act_mgr_destroy,
    .get_activation_token = act_mgr_get_token,
    .activate = act_mgr_activate,
};

static void bind_xdg_activation(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &xdg_activation_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &act_mgr_impl, data, NULL);
}

/* ---------- zwlr_screencopy_manager_v1 (v3) ---------- */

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
    if ((uint64_t)dst_stride_bytes < (uint64_t)cap_w * 4ULL) return;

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
    if (stride <= 0 || (uint64_t)stride < (uint64_t)expected_w * 4ULL) {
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

    if (with_damage) {
        if (!swm_screencopy_can_queue(f->server)) {
            f->failed = true;
            zwlr_screencopy_frame_v1_send_failed(frame_res);
            return;
        }
        /* Damage-paced capture: wait for the next presented frame in render_and_pace() */
        f->buffer_res = buffer_res;
        f->buffer_destroy.notify = on_screencopy_buffer_destroy;
        wl_resource_add_destroy_listener(buffer_res, &f->buffer_destroy);
        f->with_damage = true;
        f->pending = true;
        wl_list_insert(f->server->screencopy_pending.prev, &f->link);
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

/* ---------- zwp_pointer_gestures_v1 (v3: swipe, pinch, hold) ---------- */

struct swm_pointer_gesture {
    struct wl_resource *resource;
    struct wl_list link;
    bool active;
};

static void gesture_resource_destroy(struct wl_resource *res) {
    struct swm_pointer_gesture *g = wl_resource_get_user_data(res);
    if (!g) return;
    wl_list_remove(&g->link);
    free(g);
}

static void gesture_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_pointer_gesture_swipe_v1_interface swipe_gesture_impl = {
    .destroy = gesture_destroy,
};

static const struct zwp_pointer_gesture_pinch_v1_interface pinch_gesture_impl = {
    .destroy = gesture_destroy,
};

static const struct zwp_pointer_gesture_hold_v1_interface hold_gesture_impl = {
    .destroy = gesture_destroy,
};

static void pg_get_swipe(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *pointer) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)pointer;
    int ver = wl_resource_get_version(res);
    if (ver > 2) ver = 2;
    struct wl_resource *gr = wl_resource_create(client, &zwp_pointer_gesture_swipe_v1_interface,
                                                ver, id);
    if (!gr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_pointer_gesture *g = calloc(1, sizeof(*g));
    if (!g) {
        wl_resource_destroy(gr);
        wl_client_post_no_memory(client);
        return;
    }
    g->resource = gr;
    wl_list_insert(&s->swipe_gestures, &g->link);
    wl_resource_set_implementation(gr, &swipe_gesture_impl, g, gesture_resource_destroy);
}

static void pg_get_pinch(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *pointer) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)pointer;
    int ver = wl_resource_get_version(res);
    if (ver > 2) ver = 2;
    struct wl_resource *gr = wl_resource_create(client, &zwp_pointer_gesture_pinch_v1_interface,
                                                ver, id);
    if (!gr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_pointer_gesture *g = calloc(1, sizeof(*g));
    if (!g) {
        wl_resource_destroy(gr);
        wl_client_post_no_memory(client);
        return;
    }
    g->resource = gr;
    wl_list_insert(&s->pinch_gestures, &g->link);
    wl_resource_set_implementation(gr, &pinch_gesture_impl, g, gesture_resource_destroy);
}

static void pg_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void pg_get_hold(struct wl_client *client, struct wl_resource *res,
                        uint32_t id, struct wl_resource *pointer) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)pointer;
    struct wl_resource *gr = wl_resource_create(client, &zwp_pointer_gesture_hold_v1_interface,
                                                3, id);
    if (!gr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_pointer_gesture *g = calloc(1, sizeof(*g));
    if (!g) {
        wl_resource_destroy(gr);
        wl_client_post_no_memory(client);
        return;
    }
    g->resource = gr;
    wl_list_insert(&s->hold_gestures, &g->link);
    wl_resource_set_implementation(gr, &hold_gesture_impl, g, gesture_resource_destroy);
}

static const struct zwp_pointer_gestures_v1_interface pointer_gestures_impl = {
    .get_swipe_gesture = pg_get_swipe,
    .get_pinch_gesture = pg_get_pinch,
    .release = pg_release,
    .get_hold_gesture = pg_get_hold,
};

static void bind_pointer_gestures(struct wl_client *client, void *data,
                                  uint32_t version, uint32_t id) {
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &zwp_pointer_gestures_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &pointer_gestures_impl, data, NULL);
}

void swm_pointer_gesture_swipe_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers) {
    if (!s || s->session_lock_active) return;
    struct wl_resource *surf_res = swm_seat_active_ptr_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->swipe_gestures, link) {
        if (g->resource && wl_resource_get_client(g->resource) == c) {
            g->active = true;
            zwp_pointer_gesture_swipe_v1_send_begin(g->resource, serial, time_ms, surf_res, fingers);
        }
    }
}

void swm_pointer_gesture_swipe_update(struct swm_server *s, uint32_t time_ms, double dx, double dy) {
    if (!s || s->session_lock_active) return;
    wl_fixed_t fdx = wl_fixed_from_double(dx);
    wl_fixed_t fdy = wl_fixed_from_double(dy);
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->swipe_gestures, link) {
        if (g->active && g->resource) {
            zwp_pointer_gesture_swipe_v1_send_update(g->resource, time_ms, fdx, fdy);
        }
    }
}

void swm_pointer_gesture_swipe_end(struct swm_server *s, uint32_t time_ms, bool cancelled) {
    if (!s || !s->display) return;
    uint32_t serial = 0;
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->swipe_gestures, link) {
        if (g->active && g->resource) {
            if (serial == 0) serial = wl_display_next_serial(s->display);
            g->active = false;
            zwp_pointer_gesture_swipe_v1_send_end(g->resource, serial, time_ms, cancelled ? 1 : 0);
        }
    }
}

void swm_pointer_gesture_pinch_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers) {
    if (!s || s->session_lock_active) return;
    struct wl_resource *surf_res = swm_seat_active_ptr_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->pinch_gestures, link) {
        if (g->resource && wl_resource_get_client(g->resource) == c) {
            g->active = true;
            zwp_pointer_gesture_pinch_v1_send_begin(g->resource, serial, time_ms, surf_res, fingers);
        }
    }
}

void swm_pointer_gesture_pinch_update(struct swm_server *s, uint32_t time_ms,
                                      double dx, double dy, double scale, double rotation) {
    if (!s || s->session_lock_active) return;
    wl_fixed_t fdx = wl_fixed_from_double(dx);
    wl_fixed_t fdy = wl_fixed_from_double(dy);
    wl_fixed_t fsc = wl_fixed_from_double(scale);
    wl_fixed_t frot = wl_fixed_from_double(rotation);
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->pinch_gestures, link) {
        if (g->active && g->resource) {
            zwp_pointer_gesture_pinch_v1_send_update(g->resource, time_ms, fdx, fdy, fsc, frot);
        }
    }
}

void swm_pointer_gesture_pinch_end(struct swm_server *s, uint32_t time_ms, bool cancelled) {
    if (!s || !s->display) return;
    uint32_t serial = 0;
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->pinch_gestures, link) {
        if (g->active && g->resource) {
            if (serial == 0) serial = wl_display_next_serial(s->display);
            g->active = false;
            zwp_pointer_gesture_pinch_v1_send_end(g->resource, serial, time_ms, cancelled ? 1 : 0);
        }
    }
}

void swm_pointer_gesture_hold_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers) {
    if (!s || s->session_lock_active) return;
    struct wl_resource *surf_res = swm_seat_active_ptr_surface_res(s);
    if (!surf_res) return;
    struct wl_client *c = wl_resource_get_client(surf_res);
    uint32_t serial = wl_display_next_serial(s->display);
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->hold_gestures, link) {
        if (g->resource && wl_resource_get_client(g->resource) == c) {
            g->active = true;
            zwp_pointer_gesture_hold_v1_send_begin(g->resource, serial, time_ms, surf_res, fingers);
        }
    }
}

void swm_pointer_gesture_hold_end(struct swm_server *s, uint32_t time_ms, bool cancelled) {
    if (!s || !s->display) return;
    uint32_t serial = 0;
    struct swm_pointer_gesture *g;
    wl_list_for_each(g, &s->hold_gestures, link) {
        if (g->active && g->resource) {
            if (serial == 0) serial = wl_display_next_serial(s->display);
            g->active = false;
            zwp_pointer_gesture_hold_v1_send_end(g->resource, serial, time_ms, cancelled ? 1 : 0);
        }
    }
}

bool swm_protocols_ext_init(struct swm_server *s) {
    wl_list_init(&s->idle_notifications);
    wl_list_init(&s->idle_inhibitors);
    wl_list_init(&s->activation_tokens);
    wl_list_init(&s->screencopy_pending);
    wl_list_init(&s->swipe_gestures);
    wl_list_init(&s->pinch_gestures);
    wl_list_init(&s->hold_gestures);
    s->fractional_scale_global = wl_global_create(s->display,
                                                  &wp_fractional_scale_manager_v1_interface, 1,
                                                  s, bind_fractional_scale);
    s->viewporter_global = wl_global_create(s->display, &wp_viewporter_interface, 1,
                                            s, bind_viewporter);
    s->idle_notifier_global = wl_global_create(s->display, &ext_idle_notifier_v1_interface, 1,
                                               s, bind_idle_notifier);
    s->idle_inhibit_global = wl_global_create(s->display, &zwp_idle_inhibit_manager_v1_interface, 1,
                                              s, bind_idle_inhibit);
    s->session_lock_global = wl_global_create(s->display, &ext_session_lock_manager_v1_interface, 1,
                                               s, bind_session_lock);
    s->cursor_shape_global = wl_global_create(s->display, &wp_cursor_shape_manager_v1_interface, 1,
                                              s, bind_cursor_shape);
    s->xdg_activation_global = wl_global_create(s->display, &xdg_activation_v1_interface, 1,
                                                s, bind_xdg_activation);
    s->screencopy_global = wl_global_create(s->display, &zwlr_screencopy_manager_v1_interface, 3,
                                            s, bind_screencopy_mgr);
    s->pointer_gestures_global = wl_global_create(s->display, &zwp_pointer_gestures_v1_interface, 3,
                                                  s, bind_pointer_gestures);
    return s->fractional_scale_global && s->viewporter_global &&
           s->idle_notifier_global && s->idle_inhibit_global &&
           s->session_lock_global && s->cursor_shape_global &&
           s->xdg_activation_global && s->screencopy_global &&
           s->pointer_gestures_global;
}
