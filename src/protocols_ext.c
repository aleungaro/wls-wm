#include "server.h"
#include "fractional-scale-v1-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "ext-idle-notify-v1-server-protocol.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include "cursor-shape-v1-server-protocol.h"
#include "xdg-activation-v1-server-protocol.h"
#include "pointer-gestures-unstable-v1-server-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"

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
        surf->has_vp_src = false;
        surf->has_vp_dst = false;
        surf->pending_has_vp_src = false;
        surf->pending_has_vp_dst = false;
        surf->pending_vp_src_dirty = false;
        surf->pending_vp_dst_dirty = false;
    }
}

static void viewport_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static void viewport_set_source(struct wl_client *c, struct wl_resource *r,
                                wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) {
    (void)c;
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
        return;
    }
    if (all_unset) {
        surf->pending_has_vp_src = false;
        surf->pending_vp_src_x = 0.0;
        surf->pending_vp_src_y = 0.0;
        surf->pending_vp_src_w = 0.0;
        surf->pending_vp_src_h = 0.0;
    } else {
        surf->pending_has_vp_src = true;
        surf->pending_vp_src_x = wl_fixed_to_double(x);
        surf->pending_vp_src_y = wl_fixed_to_double(y);
        surf->pending_vp_src_w = wl_fixed_to_double(w);
        surf->pending_vp_src_h = wl_fixed_to_double(h);
    }
    surf->pending_vp_src_dirty = true;
}

static void viewport_set_destination(struct wl_client *c, struct wl_resource *r,
                                     int32_t w, int32_t h) {
    (void)c;
    struct swm_surface *surf = wl_resource_get_user_data(r);
    if (!surf) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "wl_surface was destroyed");
        return;
    }
    if (w == -1 && h == -1) {
        surf->pending_has_vp_dst = false;
        surf->pending_vp_dst_w = 0;
        surf->pending_vp_dst_h = 0;
        surf->pending_vp_dst_dirty = true;
        return;
    }
    if (w <= 0 || h <= 0 || w > SWM_MAX_BUFFER_DIM || h > SWM_MAX_BUFFER_DIM) {
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport destination");
        return;
    }
    surf->pending_vp_dst_w = w;
    surf->pending_vp_dst_h = h;
    surf->pending_has_vp_dst = true;
    surf->pending_vp_dst_dirty = true;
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
    bool paused_by_inhibit;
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
        /* Pause timer completely while inhibited (0 wakeups during video playback) */
        if (n->timer) {
            wl_event_source_timer_update(n->timer, 0);
        }
        n->paused_by_inhibit = true;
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
    if (swm_idle_is_inhibited(s)) {
        n->paused_by_inhibit = true;
        wl_event_source_timer_update(n->timer, 0);
    } else {
        wl_event_source_timer_update(n->timer, idle_timer_ms(timeout));
    }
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

void swm_idle_sync_inhibitors(struct swm_server *s) {
    if (!s || s->idle_notifications.next == NULL || wl_list_empty(&s->idle_notifications)) {
        return;
    }
    bool inhibited = swm_idle_is_inhibited(s);
    uint64_t now = swm_now_ns();
    struct swm_idle_notif *n;
    wl_list_for_each(n, &s->idle_notifications, link) {
        if (inhibited) {
            if (!n->paused_by_inhibit) {
                n->paused_by_inhibit = true;
                if (n->timer) {
                    wl_event_source_timer_update(n->timer, 0);
                }
            }
            if (n->is_idled && n->resource) {
                n->is_idled = false;
                ext_idle_notification_v1_send_resumed(n->resource);
                wl_client_flush(wl_resource_get_client(n->resource));
            }
        } else if (n->paused_by_inhibit) {
            n->paused_by_inhibit = false;
            n->last_reset_ns = now;
            if (n->timer) {
                wl_event_source_timer_update(n->timer, idle_timer_ms(n->timeout_ms));
            }
        }
    }
}

void swm_idle_notify_activity(struct swm_server *s) {
    if (!s || s->idle_notifications.next == NULL || wl_list_empty(&s->idle_notifications)) return;
    bool inhibited = swm_idle_is_inhibited(s);
    uint64_t now = swm_now_ns();
    struct swm_idle_notif *n;
    wl_list_for_each(n, &s->idle_notifications, link) {
        bool was_idled = n->is_idled;
        if (was_idled && n->resource) {
            n->is_idled = false;
            ext_idle_notification_v1_send_resumed(n->resource);
        }
        if (inhibited) {
            n->paused_by_inhibit = true;
            if (n->timer) {
                wl_event_source_timer_update(n->timer, 0);
            }
            continue;
        }
        n->paused_by_inhibit = false;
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
    swm_idle_sync_inhibitors(inh->server);
}

static void inhibitor_resource_destroy(struct wl_resource *res) {
    struct swm_idle_inhibitor *inh = wl_resource_get_user_data(res);
    if (!inh) return;
    struct swm_server *s = inh->server;
    wl_list_remove(&inh->surface_destroy.link);
    wl_list_remove(&inh->link);
    free(inh);
    swm_idle_sync_inhibitors(s);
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
    swm_idle_sync_inhibitors(s);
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

/* ---------- zxdg_output_manager_v1 (v3) ---------- */

struct swm_xdg_output {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_resource *output_res;
    struct wl_listener output_destroy;
    struct wl_list link;
};

static void on_xdg_output_wl_destroy(struct wl_listener *listener, void *data) {
    struct swm_xdg_output *xo = wl_container_of(listener, xo, output_destroy);
    (void)data;
    wl_list_remove(&xo->output_destroy.link);
    wl_list_init(&xo->output_destroy.link);
    xo->output_res = NULL;
}

static void xdg_output_send_info(struct swm_server *s, struct swm_xdg_output *xo,
                                 bool initial, bool send_wl_output_done) {
    if (!s || !xo || !xo->resource) return;
    struct wl_resource *res = xo->resource;
    int ver = wl_resource_get_version(res);
    int32_t lx = 0, ly = 0;
    int32_t lw = s->layout.viewport_w > 0.0 ? (int32_t)llround(s->layout.viewport_w) : 1280;
    int32_t lh = s->layout.viewport_h > 0.0 ? (int32_t)llround(s->layout.viewport_h) : 720;
    const char *oname = swm_output_resource_name(xo->output_res);
    if (!oname || oname[0] == '\0') {
        oname = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
            ? s->backend->ops->get_output_name(s->backend) : NULL;
    }
    const char *odesc = swm_output_resource_is_primary(xo->output_res)
        ? "wls-wm primary output" : "wls-wm secondary output";
    int hidx = swm_output_resource_head_idx(s, xo->output_res);
    if (hidx >= 0 && hidx < s->output_head_count) {
        const struct swm_output_head *h = &s->output_heads[hidx];
        lx = h->x;
        ly = h->y;
        if (h->name[0] != '\0') oname = h->name;
        if (h->description[0] != '\0') odesc = h->description;
        if (!swm_output_resource_is_primary(xo->output_res) &&
            h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
            double hsc = h->scale > 0.0 ? h->scale : 1.0;
            lw = (int32_t)llround((double)h->modes[h->current_mode_idx].width / hsc);
            lh = (int32_t)llround((double)h->modes[h->current_mode_idx].height / hsc);
            if (lw < 1) lw = 1;
            if (lh < 1) lh = 1;
        }
    }
    zxdg_output_v1_send_logical_position(res, lx, ly);
    zxdg_output_v1_send_logical_size(res, lw, lh);
    if (initial && ver >= 2) {
        zxdg_output_v1_send_name(res, (oname && oname[0] != '\0') ? oname : "wls-wm-0");
        zxdg_output_v1_send_description(res, odesc);
    }
    if (ver < 3) {
        zxdg_output_v1_send_done(res);
    } else if (send_wl_output_done && xo->output_res &&
               wl_resource_get_version(xo->output_res) >= 2) {
        wl_output_send_done(xo->output_res);
    }
}

void swm_xdg_output_send_all(struct swm_server *s, bool send_wl_output_done) {
    if (!s || wl_list_empty(&s->xdg_outputs)) return;
    struct swm_xdg_output *xo;
    wl_list_for_each(xo, &s->xdg_outputs, link) {
        xdg_output_send_info(s, xo, false, send_wl_output_done);
    }
}

void swm_xdg_output_notify_all(struct swm_server *s) {
    swm_xdg_output_send_all(s, true);
}

static void xdg_output_resource_destroy(struct wl_resource *res) {
    struct swm_xdg_output *xo = wl_resource_get_user_data(res);
    if (!xo) return;
    if (xo->output_res) {
        wl_list_remove(&xo->output_destroy.link);
        xo->output_res = NULL;
    }
    wl_list_remove(&xo->link);
    free(xo);
}

static void xdg_output_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = xdg_output_destroy,
};

static void xdg_output_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void xdg_output_mgr_get(struct wl_client *client, struct wl_resource *res,
                               uint32_t id, struct wl_resource *output_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    int ver = wl_resource_get_version(res);
    struct wl_resource *xr = wl_resource_create(client, &zxdg_output_v1_interface, ver, id);
    if (!xr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_xdg_output *xo = calloc(1, sizeof(*xo));
    if (!xo) {
        wl_resource_destroy(xr);
        wl_client_post_no_memory(client);
        return;
    }
    xo->server = s;
    xo->resource = xr;
    xo->output_res = output_res;
    wl_list_init(&xo->output_destroy.link);
    if (output_res) {
        xo->output_destroy.notify = on_xdg_output_wl_destroy;
        wl_resource_add_destroy_listener(output_res, &xo->output_destroy);
    }
    wl_list_insert(&s->xdg_outputs, &xo->link);
    wl_resource_set_implementation(xr, &xdg_output_impl, xo, xdg_output_resource_destroy);

    xdg_output_send_info(s, xo, true, true);
}

static const struct zxdg_output_manager_v1_interface xdg_output_mgr_impl = {
    .destroy = xdg_output_mgr_destroy,
    .get_xdg_output = xdg_output_mgr_get,
};

static void bind_xdg_output_mgr(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &zxdg_output_manager_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &xdg_output_mgr_impl, data, NULL);
}

bool swm_protocols_ext_init(struct swm_server *s) {
    wl_list_init(&s->idle_notifications);
    wl_list_init(&s->idle_inhibitors);
    wl_list_init(&s->activation_tokens);
    wl_list_init(&s->swipe_gestures);
    wl_list_init(&s->pinch_gestures);
    wl_list_init(&s->hold_gestures);
    wl_list_init(&s->xdg_outputs);
    s->fractional_scale_global = wl_global_create(s->display,
                                                  &wp_fractional_scale_manager_v1_interface, 1,
                                                  s, bind_fractional_scale);
    s->viewporter_global = wl_global_create(s->display, &wp_viewporter_interface, 1,
                                            s, bind_viewporter);
    s->idle_notifier_global = wl_global_create(s->display, &ext_idle_notifier_v1_interface, 1,
                                               s, bind_idle_notifier);
    s->idle_inhibit_global = wl_global_create(s->display, &zwp_idle_inhibit_manager_v1_interface, 1,
                                              s, bind_idle_inhibit);
    s->cursor_shape_global = wl_global_create(s->display, &wp_cursor_shape_manager_v1_interface, 1,
                                              s, bind_cursor_shape);
    s->xdg_activation_global = wl_global_create(s->display, &xdg_activation_v1_interface, 1,
                                                s, bind_xdg_activation);
    s->pointer_gestures_global = wl_global_create(s->display, &zwp_pointer_gestures_v1_interface, 3,
                                                  s, bind_pointer_gestures);
    s->xdg_output_global = wl_global_create(s->display, &zxdg_output_manager_v1_interface, 3,
                                            s, bind_xdg_output_mgr);
    bool lock_ok = swm_session_lock_init(s);
    bool sc_ok = swm_screencopy_init(s);
    return s->fractional_scale_global && s->viewporter_global &&
           s->idle_notifier_global && s->idle_inhibit_global &&
           lock_ok && s->cursor_shape_global &&
           s->xdg_activation_global && sc_ok &&
           s->pointer_gestures_global && s->xdg_output_global;
}
