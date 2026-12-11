#include "server.h"
#include "fractional-scale-v1-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "ext-idle-notify-v1-server-protocol.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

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
    bool is_idled;
};

static int idle_timer_ms(uint32_t timeout_ms) {
    if (timeout_ms == 0) return 1;
    if (timeout_ms > (uint32_t)INT_MAX) return INT_MAX;
    return (int)timeout_ms;
}

static int on_idle_timeout(void *data) {
    struct swm_idle_notif *n = data;
    if (!n || !n->resource) return 0;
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
    struct swm_idle_notif *n;
    wl_list_for_each(n, &s->idle_notifications, link) {
        if (n->is_idled && n->resource) {
            n->is_idled = false;
            ext_idle_notification_v1_send_resumed(n->resource);
        }
        if (n->timer) {
            wl_event_source_timer_update(n->timer, idle_timer_ms(n->timeout_ms));
        }
    }
}

bool swm_protocols_ext_init(struct swm_server *s) {
    wl_list_init(&s->idle_notifications);
    s->fractional_scale_global = wl_global_create(s->display,
                                                  &wp_fractional_scale_manager_v1_interface, 1,
                                                  s, bind_fractional_scale);
    s->viewporter_global = wl_global_create(s->display, &wp_viewporter_interface, 1,
                                            s, bind_viewporter);
    s->idle_notifier_global = wl_global_create(s->display, &ext_idle_notifier_v1_interface, 1,
                                               s, bind_idle_notifier);
    return s->fractional_scale_global && s->viewporter_global && s->idle_notifier_global;
}
