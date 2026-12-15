#define _GNU_SOURCE
#include "server.h"
#include "primary-selection-unstable-v1-server-protocol.h"
#include "wlr-data-control-unstable-v1-server-protocol.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#define SWM_MAX_MIMES    32
#define SWM_MAX_MIME_LEN 128

bool swm_data_mime_valid(const char *mime_type) {
    if (!mime_type || mime_type[0] == '\0') return false;
    return strlen(mime_type) <= SWM_MAX_MIME_LEN;
}

bool swm_data_control_can_deliver(const struct swm_server *s) {
    return s != NULL && !s->session_lock_active;
}

struct swm_data_control_source {
    struct swm_server *server;
    struct wl_resource *resource;
    char *mimes[SWM_MAX_MIMES];
    int mime_count;
    bool used;
    struct wl_list wl_offers; /* struct swm_data_offer */
    struct wl_list ps_offers; /* struct swm_primary_offer */
    struct wl_list dc_offers; /* struct swm_dc_offer */
};

struct swm_dc_offer {
    struct swm_server *server;
    struct swm_data_source *wl_source;
    struct swm_primary_source *ps_source;
    struct swm_data_control_source *dc_source;
    struct wl_resource *resource;
    struct wl_list link; /* owning source's dc_offers */
};

struct swm_dc_device {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link; /* server->data_control_devices */
};

static void broadcast_dc_selection(struct swm_server *s);
static void broadcast_dc_primary(struct swm_server *s);

struct swm_data_source {
    struct swm_server *server;
    struct wl_resource *resource;
    char *mimes[SWM_MAX_MIMES];
    int mime_count;
    uint32_t dnd_actions;
    bool actions_set;
    struct wl_list offers;    /* struct swm_data_offer */
    struct wl_list dc_offers; /* struct swm_dc_offer */
};

struct swm_data_offer {
    struct swm_server *server;
    struct swm_data_source *source;
    struct swm_data_control_source *dc_source;
    struct wl_resource *resource;
    struct wl_list link; /* source->offers OR dc_source->wl_offers */
    bool is_dnd;
    bool dropped;
    bool finished;
    bool action_sent;
    uint32_t dnd_actions;
    uint32_t preferred_action;
};

struct swm_data_device {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link; /* server->data_devices */
};

static bool client_has_seat_focus(const struct swm_server *s, const struct wl_client *client) {
    if (!s || !client || s->session_lock_active) return false;
    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        return wl_resource_get_client(s->layer_kb_focus->surface->resource) == client;
    }
    if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        return wl_resource_get_client(s->keyboard_focus->surface->resource) == client;
    }
    return false;
}

/* ---------- DnD Helpers ---------- */

#define SWM_DND_VALID_ACTIONS \
    (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | \
     WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE | \
     WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

bool swm_dnd_is_active(const struct swm_server *s) {
    return s && (s->dnd_source != NULL || s->dnd_origin != NULL);
}

uint32_t swm_dnd_choose_action(uint32_t src_actions, uint32_t dst_actions,
                               uint32_t dst_preferred) {
    uint32_t avail = src_actions & dst_actions & SWM_DND_VALID_ACTIONS;
    if (avail == 0) return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    if (dst_preferred != 0 && (dst_preferred & (dst_preferred - 1u)) == 0 &&
        (avail & dst_preferred)) {
        return dst_preferred;
    }
    if (avail & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    }
    if (avail & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    }
    if (avail & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
    }
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static void send_dnd_leave_to_client(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return;
    struct swm_data_device *dd;
    wl_list_for_each(dd, &s->data_devices, link) {
        if (dd->resource && wl_resource_get_client(dd->resource) == client) {
            wl_data_device_send_leave(dd->resource);
        }
    }
}

static struct swm_data_device *find_data_device_for_client(struct swm_server *s,
                                                           struct wl_client *client) {
    if (!s || !client) return NULL;
    struct swm_data_device *dd;
    wl_list_for_each(dd, &s->data_devices, link) {
        if (dd->resource && wl_resource_get_client(dd->resource) == client) {
            return dd;
        }
    }
    return NULL;
}

static void dnd_detach_offer(struct swm_data_offer *offer) {
    if (!offer || !offer->is_dnd || offer->dropped) return;
    offer->source = NULL;
    wl_list_remove(&offer->link);
    wl_list_init(&offer->link);
}

static void dnd_clear_state(struct swm_server *s) {
    if (!s) return;
    s->dnd_source = NULL;
    s->dnd_origin = NULL;
    s->dnd_icon = NULL;
    s->dnd_focus_surface = NULL;
    s->dnd_offer = NULL;
    s->dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    s->dnd_accepted = false;
}

/* ---------- wl_data_offer ---------- */

static void offer_resource_destroy(struct wl_resource *res) {
    struct swm_data_offer *offer = wl_resource_get_user_data(res);
    if (!offer) return;
    if (offer->server && offer->server->dnd_offer == offer) {
        offer->server->dnd_offer = NULL;
    }
    wl_list_remove(&offer->link);
    free(offer);
}

static void offer_accept(struct wl_client *c, struct wl_resource *r,
                         uint32_t serial, const char *mime) {
    (void)c; (void)serial;
    struct swm_data_offer *offer = wl_resource_get_user_data(r);
    if (!offer || !offer->is_dnd || !offer->source || !offer->source->server) return;
    struct swm_server *s = offer->source->server;
    if (s->dnd_offer != offer) return;
    s->dnd_accepted = (mime != NULL);
    if (offer->source->resource) {
        wl_data_source_send_target(offer->source->resource, mime);
    }
}

static void offer_receive(struct wl_client *c, struct wl_resource *r,
                          const char *mime, int32_t fd) {
    struct swm_data_offer *offer = wl_resource_get_user_data(r);
    if (offer && offer->server && swm_data_mime_valid(mime)) {
        struct swm_server *s = offer->server;
        bool allowed = offer->is_dnd
            ? (!s->session_lock_active && (offer == s->dnd_offer || offer->dropped))
            : client_has_seat_focus(s, c);
        if (allowed) {
            if (offer->source && offer->source->resource) {
                wl_data_source_send_send(offer->source->resource, mime, fd);
            } else if (offer->dc_source && offer->dc_source->resource) {
                zwlr_data_control_source_v1_send_send(offer->dc_source->resource, mime, fd);
            }
        }
    }
    /* Wayland duplicated the fd when transmitting; compositor must close its copy */
    close(fd);
}

static void offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void offer_finish(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_data_offer *offer = wl_resource_get_user_data(r);
    if (!offer || !offer->is_dnd || !offer->dropped) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                               "finish called on non-DnD or un-dropped offer");
        return;
    }
    if (offer->finished) return;
    offer->finished = true;
    if (offer->source) {
        if (offer->source->resource && wl_resource_get_version(offer->source->resource) >= 3) {
            wl_data_source_send_dnd_finished(offer->source->resource);
        }
        if (offer->source->server && offer->source->server->dnd_offer == offer) {
            offer->source->server->dnd_offer = NULL;
        }
    }
}

static void offer_set_actions(struct wl_client *c, struct wl_resource *r,
                              uint32_t dnd_actions, uint32_t preferred_action) {
    (void)c;
    if (dnd_actions & ~SWM_DND_VALID_ACTIONS) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,
                               "invalid dnd action mask");
        return;
    }
    if ((preferred_action & ~SWM_DND_VALID_ACTIONS) ||
        (preferred_action != 0 && (preferred_action & (preferred_action - 1u)) != 0)) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_ACTION,
                               "invalid preferred dnd action");
        return;
    }
    struct swm_data_offer *offer = wl_resource_get_user_data(r);
    if (!offer || !offer->is_dnd || !offer->source || !offer->source->server) return;
    struct swm_server *s = offer->source->server;
    if (s->dnd_offer != offer) return;

    offer->dnd_actions = dnd_actions;
    offer->preferred_action = preferred_action;
    uint32_t chosen = swm_dnd_choose_action(offer->source->dnd_actions,
                                            dnd_actions, preferred_action);
    if (chosen != s->dnd_action || !offer->action_sent) {
        s->dnd_action = chosen;
        offer->action_sent = true;
        if (wl_resource_get_version(r) >= 3) {
            wl_data_offer_send_action(r, chosen);
        }
        if (offer->source->resource && wl_resource_get_version(offer->source->resource) >= 3) {
            wl_data_source_send_action(offer->source->resource, chosen);
        }
    }
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = offer_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

/* ---------- wl_data_source ---------- */

static void send_selection_to_device(struct swm_data_device *dd,
                                     struct swm_data_source *src,
                                     struct swm_data_control_source *dc_src) {
    if (!dd || !dd->resource) return;
    if (!src && !dc_src) {
        wl_data_device_send_selection(dd->resource, NULL);
        return;
    }

    struct wl_client *client = wl_resource_get_client(dd->resource);
    int ver = wl_resource_get_version(dd->resource);
    struct wl_resource *offer_res = wl_resource_create(client, &wl_data_offer_interface, ver, 0);
    if (!offer_res) {
        wl_client_post_no_memory(client);
        return;
    }

    struct swm_data_offer *offer = calloc(1, sizeof(*offer));
    if (!offer) {
        wl_resource_destroy(offer_res);
        wl_client_post_no_memory(client);
        return;
    }
    offer->server = dd->server;
    offer->source = src;
    offer->dc_source = dc_src;
    offer->resource = offer_res;
    if (src) {
        wl_list_insert(&src->offers, &offer->link);
    } else {
        wl_list_insert(&dc_src->wl_offers, &offer->link);
    }
    wl_resource_set_implementation(offer_res, &data_offer_impl, offer, offer_resource_destroy);

    wl_data_device_send_data_offer(dd->resource, offer_res);
    if (src) {
        for (int i = 0; i < src->mime_count; i++) {
            wl_data_offer_send_offer(offer_res, src->mimes[i]);
        }
    } else {
        for (int i = 0; i < dc_src->mime_count; i++) {
            wl_data_offer_send_offer(offer_res, dc_src->mimes[i]);
        }
    }
    wl_data_device_send_selection(dd->resource, offer_res);
}

void swm_data_send_selection(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return;
    struct swm_data_device *dd;
    wl_list_for_each(dd, &s->data_devices, link) {
        if (wl_resource_get_client(dd->resource) == client) {
            send_selection_to_device(dd, s->selection_source, s->dc_selection_source);
        }
    }
}

static void source_resource_destroy(struct wl_resource *res) {
    struct swm_data_source *src = wl_resource_get_user_data(res);
    if (!src) return;

    struct swm_server *s = src->server;
    if (s && s->dnd_source == src) {
        s->dnd_source = NULL;
        if (s->dnd_focus_surface && s->dnd_focus_surface->resource) {
            send_dnd_leave_to_client(s, wl_resource_get_client(s->dnd_focus_surface->resource));
        }
        dnd_clear_state(s);
        swm_schedule_redraw(s);
    }

    /* Detach every outstanding wl_data_offer so none hold a dangling source pointer */
    struct swm_data_offer *offer, *tmp;
    wl_list_for_each_safe(offer, tmp, &src->offers, link) {
        if (s && s->dnd_offer == offer) {
            s->dnd_offer = NULL;
        }
        offer->source = NULL;
        wl_list_remove(&offer->link);
        wl_list_init(&offer->link);
    }

    /* Detach every outstanding data-control offer referencing this source */
    struct swm_dc_offer *dco, *dco_tmp;
    wl_list_for_each_safe(dco, dco_tmp, &src->dc_offers, link) {
        dco->wl_source = NULL;
        wl_list_remove(&dco->link);
        wl_list_init(&dco->link);
    }

    if (s && s->selection_source == src) {
        s->selection_source = NULL;
        struct wl_resource *kb_res = NULL;
        if (s->layer_kb_focus && s->layer_kb_focus->surface) {
            kb_res = s->layer_kb_focus->surface->resource;
        } else if (s->keyboard_focus && s->keyboard_focus->surface) {
            kb_res = s->keyboard_focus->surface->resource;
        }
        if (kb_res) {
            swm_data_send_selection(s, wl_resource_get_client(kb_res));
        }
        broadcast_dc_selection(s);
    }

    for (int i = 0; i < src->mime_count; i++) {
        free(src->mimes[i]);
    }
    free(src);
}

static void source_offer(struct wl_client *c, struct wl_resource *r, const char *mime_type) {
    struct swm_data_source *src = wl_resource_get_user_data(r);
    (void)c;
    if (!src || !mime_type || mime_type[0] == '\0' || src->mime_count >= SWM_MAX_MIMES) {
        return;
    }
    if (strlen(mime_type) > SWM_MAX_MIME_LEN) return;
    for (int i = 0; i < src->mime_count; i++) {
        if (strcmp(src->mimes[i], mime_type) == 0) return;
    }
    char *copy = strdup(mime_type);
    if (copy) {
        src->mimes[src->mime_count++] = copy;
    }
}

static void source_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void source_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t actions) {
    (void)c;
    if (actions & ~SWM_DND_VALID_ACTIONS) {
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                               "invalid source dnd action mask");
        return;
    }
    struct swm_data_source *src = wl_resource_get_user_data(r);
    if (!src) return;
    if (src->actions_set) {
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                               "source dnd actions already set");
        return;
    }
    src->dnd_actions = actions;
    src->actions_set = true;
}

static const struct wl_data_source_interface data_source_impl = {
    .offer = source_offer,
    .destroy = source_destroy,
    .set_actions = source_set_actions,
};

/* ---------- wl_data_device ---------- */

static void device_resource_destroy(struct wl_resource *res) {
    struct swm_data_device *dd = wl_resource_get_user_data(res);
    if (!dd) return;
    wl_list_remove(&dd->link);
    free(dd);
}

void swm_dnd_cancel(struct swm_server *s) {
    if (!swm_dnd_is_active(s)) return;
    struct swm_surface *focus = s->dnd_focus_surface;
    struct swm_data_source *src = s->dnd_source;
    dnd_detach_offer(s->dnd_offer);
    if (src) {
        struct swm_data_offer *offer, *tmp;
        wl_list_for_each_safe(offer, tmp, &src->offers, link) {
            dnd_detach_offer(offer);
        }
    }
    dnd_clear_state(s);

    if (focus && focus->resource) {
        send_dnd_leave_to_client(s, wl_resource_get_client(focus->resource));
    }
    if (src && src->resource) {
        wl_data_source_send_cancelled(src->resource);
    }
    swm_schedule_redraw(s);
}

void swm_dnd_on_surface_destroy(struct swm_server *s, struct swm_surface *surf) {
    if (!s || !surf) return;
    if (s->dnd_icon == surf) {
        s->dnd_icon = NULL;
        swm_schedule_redraw(s);
    }
    if (s->dnd_focus_surface == surf) {
        dnd_detach_offer(s->dnd_offer);
        s->dnd_focus_surface = NULL;
        s->dnd_offer = NULL;
        s->dnd_accepted = false;
        s->dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        if (s->dnd_source && s->dnd_source->resource) {
            wl_data_source_send_target(s->dnd_source->resource, NULL);
            if (wl_resource_get_version(s->dnd_source->resource) >= 3) {
                wl_data_source_send_action(s->dnd_source->resource,
                                           WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
            }
        }
    }
    if (s->dnd_origin == surf) {
        swm_dnd_cancel(s);
    }
}

void swm_dnd_motion(struct swm_server *s, uint32_t time_ms, double x, double y) {
    if (!swm_dnd_is_active(s)) return;
    if (s->session_lock_active) {
        swm_dnd_cancel(s);
        return;
    }

    double sx = 0.0, sy = 0.0;
    struct swm_surface *target = swm_seat_surface_at(s, x, y, &sx, &sy);

    if (target != s->dnd_focus_surface) {
        if (s->dnd_focus_surface && s->dnd_focus_surface->resource) {
            send_dnd_leave_to_client(s, wl_resource_get_client(s->dnd_focus_surface->resource));
        }
        dnd_detach_offer(s->dnd_offer);
        s->dnd_focus_surface = target;
        s->dnd_offer = NULL;
        s->dnd_accepted = false;
        s->dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        if (s->dnd_source && s->dnd_source->resource) {
            wl_data_source_send_target(s->dnd_source->resource, NULL);
            if (wl_resource_get_version(s->dnd_source->resource) >= 3) {
                wl_data_source_send_action(s->dnd_source->resource,
                                           WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
            }
        }

        if (target && target->resource) {
            struct wl_client *tc = wl_resource_get_client(target->resource);
            struct swm_data_device *dd = find_data_device_for_client(s, tc);
            if (dd && dd->resource) {
                struct wl_resource *offer_res = NULL;
                if (s->dnd_source) {
                    int ver = wl_resource_get_version(dd->resource);
                    offer_res = wl_resource_create(tc, &wl_data_offer_interface, ver, 0);
                    if (offer_res) {
                        struct swm_data_offer *offer = calloc(1, sizeof(*offer));
                        if (offer) {
                            offer->server = s;
                            offer->source = s->dnd_source;
                            offer->resource = offer_res;
                            offer->is_dnd = true;
                            wl_list_insert(&s->dnd_source->offers, &offer->link);
                            wl_resource_set_implementation(offer_res, &data_offer_impl,
                                                           offer, offer_resource_destroy);
                            wl_data_device_send_data_offer(dd->resource, offer_res);
                            for (int i = 0; i < s->dnd_source->mime_count; i++) {
                                wl_data_offer_send_offer(offer_res, s->dnd_source->mimes[i]);
                            }
                            if (ver >= 3) {
                                wl_data_offer_send_source_actions(offer_res,
                                                                  s->dnd_source->dnd_actions);
                            }
                            s->dnd_offer = offer;
                        } else {
                            wl_resource_destroy(offer_res);
                            offer_res = NULL;
                        }
                    }
                }
                uint32_t serial = wl_display_next_serial(s->display);
                wl_data_device_send_enter(dd->resource, serial, target->resource,
                                          wl_fixed_from_double(sx), wl_fixed_from_double(sy),
                                          offer_res);
            }
        }
        return;
    }

    if (target && target->resource) {
        struct wl_client *tc = wl_resource_get_client(target->resource);
        struct swm_data_device *dd = find_data_device_for_client(s, tc);
        if (dd && dd->resource) {
            wl_data_device_send_motion(dd->resource, time_ms,
                                       wl_fixed_from_double(sx), wl_fixed_from_double(sy));
        }
    }
}

void swm_dnd_drop(struct swm_server *s) {
    if (!swm_dnd_is_active(s)) return;
    if (s->session_lock_active) {
        swm_dnd_cancel(s);
        return;
    }

    struct swm_surface *focus = s->dnd_focus_surface;
    struct swm_data_source *src = s->dnd_source;
    bool accepted = s->dnd_accepted;
    if (src && src->actions_set && s->dnd_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE) {
        accepted = false;
    }

    if (focus && focus->resource && (accepted || !src)) {
        struct wl_client *tc = wl_resource_get_client(focus->resource);
        struct swm_data_device *dd = find_data_device_for_client(s, tc);
        if (s->dnd_offer) {
            s->dnd_offer->dropped = true;
        }
        dnd_clear_state(s);
        if (dd && dd->resource) {
            wl_data_device_send_drop(dd->resource);
        }
        if (src && src->resource && wl_resource_get_version(src->resource) >= 3) {
            wl_data_source_send_dnd_drop_performed(src->resource);
        }
        swm_schedule_redraw(s);
    } else {
        swm_dnd_cancel(s);
    }
}

static void device_start_drag(struct wl_client *c, struct wl_resource *r,
                              struct wl_resource *source, struct wl_resource *origin,
                              struct wl_resource *icon, uint32_t serial) {
    struct swm_data_device *dd = wl_resource_get_user_data(r);
    if (!dd || !dd->server) {
        if (source) wl_data_source_send_cancelled(source);
        return;
    }
    struct swm_server *s = dd->server;

    if (s->session_lock_active || !origin || wl_resource_get_client(origin) != c ||
        s->pressed_buttons == 0 || serial != s->last_ptr_button_serial ||
        (!swm_seat_client_has_pointer_focus(s, c) && !client_has_seat_focus(s, c))) {
        if (source) {
            wl_data_source_send_cancelled(source);
        }
        return;
    }

    struct swm_surface *origin_surf = wl_resource_get_user_data(origin);
    if (!origin_surf) {
        if (source) wl_data_source_send_cancelled(source);
        return;
    }

    struct swm_surface *icon_surf = NULL;
    if (icon) {
        icon_surf = wl_resource_get_user_data(icon);
        if (!icon_surf || swm_surface_has_role(icon_surf) || icon_surf == s->cursor_surface) {
            wl_resource_post_error(r, WL_DATA_DEVICE_ERROR_ROLE,
                                   "drag icon surface already has a role");
            return;
        }
    }

    if (swm_dnd_is_active(s)) {
        swm_dnd_cancel(s);
    }

    s->dnd_source = source ? wl_resource_get_user_data(source) : NULL;
    s->dnd_origin = origin_surf;
    s->dnd_icon = icon_surf;
    s->dnd_focus_surface = NULL;
    s->dnd_offer = NULL;
    s->dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    s->dnd_accepted = false;

    swm_seat_clear_pointer_focus(s);
    swm_dnd_motion(s, swm_now_ms(), s->pointer_x, s->pointer_y);
    if (s->dnd_icon) {
        swm_schedule_redraw(s);
    }
}

static void device_set_selection(struct wl_client *c, struct wl_resource *r,
                                 struct wl_resource *source_res, uint32_t serial) {
    struct swm_data_device *dd = wl_resource_get_user_data(r);
    (void)serial;
    if (!dd || !dd->server) return;
    struct swm_server *s = dd->server;

    /* Security (S1): only the focused client may claim or clear the clipboard */
    if (!client_has_seat_focus(s, c)) {
        if (source_res) {
            wl_data_source_send_cancelled(source_res);
        }
        return;
    }

    struct swm_data_source *next = source_res ? wl_resource_get_user_data(source_res) : NULL;
    if (s->selection_source == next && s->dc_selection_source == NULL) return;

    if (s->selection_source && s->selection_source->resource) {
        wl_data_source_send_cancelled(s->selection_source->resource);
    }
    if (s->dc_selection_source && s->dc_selection_source->resource) {
        zwlr_data_control_source_v1_send_cancelled(s->dc_selection_source->resource);
    }
    s->dc_selection_source = NULL;
    s->selection_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
    broadcast_dc_selection(s);
}

static void device_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag = device_start_drag,
    .set_selection = device_set_selection,
    .release = device_release,
};

/* ---------- wl_data_device_manager ---------- */

static void mgr_create_data_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *sres = wl_resource_create(client, &wl_data_source_interface,
                                                  wl_resource_get_version(res), id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_data_source *src = calloc(1, sizeof(*src));
    if (!src) {
        wl_resource_destroy(sres);
        wl_client_post_no_memory(client);
        return;
    }
    src->server = s;
    src->resource = sres;
    wl_list_init(&src->offers);
    wl_list_init(&src->dc_offers);
    wl_resource_set_implementation(sres, &data_source_impl, src, source_resource_destroy);
}

static void mgr_get_data_device(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *seat_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat_res;
    struct wl_resource *dres = wl_resource_create(client, &wl_data_device_interface,
                                                  wl_resource_get_version(res), id);
    if (!dres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_data_device *dd = calloc(1, sizeof(*dd));
    if (!dd) {
        wl_resource_destroy(dres);
        wl_client_post_no_memory(client);
        return;
    }
    dd->server = s;
    dd->resource = dres;
    wl_list_insert(&s->data_devices, &dd->link);
    wl_resource_set_implementation(dres, &data_device_impl, dd, device_resource_destroy);

    /* If this client currently holds keyboard focus, deliver active clipboard selection (WS9) */
    if (client_has_seat_focus(s, client)) {
        send_selection_to_device(dd, s->selection_source, s->dc_selection_source);
    }
}

static const struct wl_data_device_manager_interface data_device_mgr_impl = {
    .create_data_source = mgr_create_data_source,
    .get_data_device = mgr_get_data_device,
};

static void bind_data_device_mgr(struct wl_client *client, void *data,
                                 uint32_t version, uint32_t id) {
    uint32_t v = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &wl_data_device_manager_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &data_device_mgr_impl, data, NULL);
}

/* ---------- zwp_primary_selection_v1 (Middle-Click Paste) ---------- */

struct swm_primary_source {
    struct swm_server *server;
    struct wl_resource *resource;
    char *mimes[SWM_MAX_MIMES];
    int mime_count;
    struct wl_list offers;
    struct wl_list dc_offers;
};

struct swm_primary_offer {
    struct swm_server *server;
    struct swm_primary_source *source;
    struct swm_data_control_source *dc_source;
    struct wl_resource *resource;
    struct wl_list link;
};

struct swm_primary_device {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link;
};

static void ps_offer_resource_destroy(struct wl_resource *res) {
    struct swm_primary_offer *off = wl_resource_get_user_data(res);
    if (!off) return;
    wl_list_remove(&off->link);
    off->source = NULL;
    off->dc_source = NULL;
    free(off);
}

static void ps_offer_receive(struct wl_client *client, struct wl_resource *res,
                             const char *mime_type, int32_t fd) {
    struct swm_primary_offer *off = wl_resource_get_user_data(res);
    if (!off || !off->server || !swm_data_mime_valid(mime_type) ||
        !client_has_seat_focus(off->server, client)) {
        close(fd);
        return;
    }
    if (off->source && off->source->resource) {
        zwp_primary_selection_source_v1_send_send(off->source->resource, mime_type, fd);
    } else if (off->dc_source && off->dc_source->resource) {
        zwlr_data_control_source_v1_send_send(off->dc_source->resource, mime_type, fd);
    }
    close(fd);
}

static void ps_offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_primary_selection_offer_v1_interface ps_offer_impl = {
    .receive = ps_offer_receive,
    .destroy = ps_offer_destroy,
};

static void send_primary_to_device(struct swm_primary_device *pd,
                                   struct swm_primary_source *src,
                                   struct swm_data_control_source *dc_src) {
    if (!pd || !pd->resource) return;
    bool has_src = (src && src->resource && src->mime_count > 0);
    bool has_dc = (dc_src && dc_src->resource && dc_src->mime_count > 0);
    if (!has_src && !has_dc) {
        zwp_primary_selection_device_v1_send_selection(pd->resource, NULL);
        return;
    }
    struct wl_client *client = wl_resource_get_client(pd->resource);
    struct wl_resource *ores = wl_resource_create(client, &zwp_primary_selection_offer_v1_interface, 1, 0);
    if (!ores) {
        zwp_primary_selection_device_v1_send_selection(pd->resource, NULL);
        return;
    }
    struct swm_primary_offer *off = calloc(1, sizeof(*off));
    if (!off) {
        wl_resource_destroy(ores);
        zwp_primary_selection_device_v1_send_selection(pd->resource, NULL);
        return;
    }
    off->server = pd->server;
    off->source = has_src ? src : NULL;
    off->dc_source = has_src ? NULL : dc_src;
    off->resource = ores;
    if (has_src) {
        wl_list_insert(&src->offers, &off->link);
    } else {
        wl_list_insert(&dc_src->ps_offers, &off->link);
    }
    wl_resource_set_implementation(ores, &ps_offer_impl, off, ps_offer_resource_destroy);

    zwp_primary_selection_device_v1_send_data_offer(pd->resource, ores);
    if (has_src) {
        for (int i = 0; i < src->mime_count; i++) {
            zwp_primary_selection_offer_v1_send_offer(ores, src->mimes[i]);
        }
    } else {
        for (int i = 0; i < dc_src->mime_count; i++) {
            zwp_primary_selection_offer_v1_send_offer(ores, dc_src->mimes[i]);
        }
    }
    zwp_primary_selection_device_v1_send_selection(pd->resource, ores);
}

void swm_primary_send_selection(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return;
    struct swm_primary_device *pd;
    wl_list_for_each(pd, &s->primary_devices, link) {
        if (pd->resource && wl_resource_get_client(pd->resource) == client) {
            send_primary_to_device(pd, s->primary_source, s->dc_primary_source);
        }
    }
}

static void ps_source_resource_destroy(struct wl_resource *res) {
    struct swm_primary_source *src = wl_resource_get_user_data(res);
    if (!src) return;
    struct swm_primary_offer *off, *tmp;
    wl_list_for_each_safe(off, tmp, &src->offers, link) {
        wl_list_remove(&off->link);
        wl_list_init(&off->link);
        off->source = NULL;
    }
    struct swm_dc_offer *dco, *dco_tmp;
    wl_list_for_each_safe(dco, dco_tmp, &src->dc_offers, link) {
        wl_list_remove(&dco->link);
        wl_list_init(&dco->link);
        dco->ps_source = NULL;
    }
    if (src->server && src->server->primary_source == src) {
        src->server->primary_source = NULL;
        struct swm_server *s = src->server;
        if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
        } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
        }
        broadcast_dc_primary(s);
    }
    for (int i = 0; i < src->mime_count; i++) {
        free(src->mimes[i]);
    }
    free(src);
}

static void ps_source_offer(struct wl_client *c, struct wl_resource *r, const char *mime_type) {
    (void)c;
    struct swm_primary_source *src = wl_resource_get_user_data(r);
    if (!src || !mime_type || mime_type[0] == '\0' || src->mime_count >= SWM_MAX_MIMES) return;
    if (strlen(mime_type) > SWM_MAX_MIME_LEN) return;
    for (int i = 0; i < src->mime_count; i++) {
        if (strcmp(src->mimes[i], mime_type) == 0) return;
    }
    char *dup = strdup(mime_type);
    if (dup) src->mimes[src->mime_count++] = dup;
}

static void ps_source_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_primary_selection_source_v1_interface ps_source_impl = {
    .offer = ps_source_offer,
    .destroy = ps_source_destroy,
};

static void ps_device_resource_destroy(struct wl_resource *res) {
    struct swm_primary_device *pd = wl_resource_get_user_data(res);
    if (!pd) return;
    wl_list_remove(&pd->link);
    free(pd);
}

static void ps_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *source_res, uint32_t serial) {
    (void)serial;
    struct swm_primary_device *pd = wl_resource_get_user_data(res);
    if (!pd || !pd->server) return;
    struct swm_server *s = pd->server;

    if (!client_has_seat_focus(s, client)) {
        if (source_res) {
            zwp_primary_selection_source_v1_send_cancelled(source_res);
        }
        return;
    }

    struct swm_primary_source *next = source_res ? wl_resource_get_user_data(source_res) : NULL;
    if (s->primary_source == next && s->dc_primary_source == NULL) return;

    if (s->primary_source && s->primary_source->resource) {
        zwp_primary_selection_source_v1_send_cancelled(s->primary_source->resource);
    }
    if (s->dc_primary_source && s->dc_primary_source->resource) {
        zwlr_data_control_source_v1_send_cancelled(s->dc_primary_source->resource);
    }
    s->dc_primary_source = NULL;
    s->primary_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
    broadcast_dc_primary(s);
}

static void ps_device_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_primary_selection_device_v1_interface ps_device_impl = {
    .set_selection = ps_device_set_selection,
    .destroy = ps_device_destroy,
};

static void ps_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *sres = wl_resource_create(client, &zwp_primary_selection_source_v1_interface, 1, id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_primary_source *src = calloc(1, sizeof(*src));
    if (!src) {
        wl_resource_destroy(sres);
        wl_client_post_no_memory(client);
        return;
    }
    src->server = s;
    src->resource = sres;
    wl_list_init(&src->offers);
    wl_list_init(&src->dc_offers);
    wl_resource_set_implementation(sres, &ps_source_impl, src, ps_source_resource_destroy);
}

static void ps_mgr_get_device(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *seat_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat_res;
    struct wl_resource *dres = wl_resource_create(client, &zwp_primary_selection_device_v1_interface, 1, id);
    if (!dres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_primary_device *pd = calloc(1, sizeof(*pd));
    if (!pd) {
        wl_resource_destroy(dres);
        wl_client_post_no_memory(client);
        return;
    }
    pd->server = s;
    pd->resource = dres;
    wl_list_insert(&s->primary_devices, &pd->link);
    wl_resource_set_implementation(dres, &ps_device_impl, pd, ps_device_resource_destroy);

    if (client_has_seat_focus(s, client)) {
        send_primary_to_device(pd, s->primary_source, s->dc_primary_source);
    }
}

static void ps_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_primary_selection_device_manager_v1_interface ps_mgr_impl = {
    .create_source = ps_mgr_create_source,
    .get_device = ps_mgr_get_device,
    .destroy = ps_mgr_destroy,
};

static void bind_primary_selection_mgr(struct wl_client *client, void *data,
                                       uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client,
                                                 &zwp_primary_selection_device_manager_v1_interface,
                                                 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &ps_mgr_impl, data, NULL);
}

/* ---------- zwlr_data_control_manager_v1 (v2: wl-copy/wl-paste/cliphist) ---------- */

static void dc_offer_resource_destroy(struct wl_resource *res) {
    struct swm_dc_offer *off = wl_resource_get_user_data(res);
    if (!off) return;
    wl_list_remove(&off->link);
    off->wl_source = NULL;
    off->ps_source = NULL;
    off->dc_source = NULL;
    free(off);
}

static void dc_offer_receive(struct wl_client *client, struct wl_resource *res,
                             const char *mime_type, int32_t fd) {
    (void)client;
    struct swm_dc_offer *off = wl_resource_get_user_data(res);
    if (!off || !swm_data_control_can_deliver(off->server) || !swm_data_mime_valid(mime_type)) {
        close(fd);
        return;
    }
    if (off->wl_source && off->wl_source->resource) {
        wl_data_source_send_send(off->wl_source->resource, mime_type, fd);
    } else if (off->ps_source && off->ps_source->resource) {
        zwp_primary_selection_source_v1_send_send(off->ps_source->resource, mime_type, fd);
    } else if (off->dc_source && off->dc_source->resource) {
        zwlr_data_control_source_v1_send_send(off->dc_source->resource, mime_type, fd);
    }
    close(fd);
}

static void dc_offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_data_control_offer_v1_interface dc_offer_impl = {
    .receive = dc_offer_receive,
    .destroy = dc_offer_destroy,
};

static struct wl_resource *create_dc_offer(struct swm_dc_device *dd,
                                           struct swm_data_source *wl_src,
                                           struct swm_primary_source *ps_src,
                                           struct swm_data_control_source *dc_src) {
    if (!dd || !dd->resource) return NULL;
    struct wl_client *client = wl_resource_get_client(dd->resource);
    struct wl_resource *ores = wl_resource_create(client, &zwlr_data_control_offer_v1_interface, 1, 0);
    if (!ores) {
        wl_client_post_no_memory(client);
        return NULL;
    }
    struct swm_dc_offer *off = calloc(1, sizeof(*off));
    if (!off) {
        wl_resource_destroy(ores);
        wl_client_post_no_memory(client);
        return NULL;
    }
    off->server = dd->server;
    off->wl_source = wl_src;
    off->ps_source = ps_src;
    off->dc_source = dc_src;
    off->resource = ores;
    if (wl_src) {
        wl_list_insert(&wl_src->dc_offers, &off->link);
    } else if (ps_src) {
        wl_list_insert(&ps_src->dc_offers, &off->link);
    } else if (dc_src) {
        wl_list_insert(&dc_src->dc_offers, &off->link);
    } else {
        wl_list_init(&off->link);
    }
    wl_resource_set_implementation(ores, &dc_offer_impl, off, dc_offer_resource_destroy);

    zwlr_data_control_device_v1_send_data_offer(dd->resource, ores);
    if (wl_src) {
        for (int i = 0; i < wl_src->mime_count; i++) {
            zwlr_data_control_offer_v1_send_offer(ores, wl_src->mimes[i]);
        }
    } else if (ps_src) {
        for (int i = 0; i < ps_src->mime_count; i++) {
            zwlr_data_control_offer_v1_send_offer(ores, ps_src->mimes[i]);
        }
    } else if (dc_src) {
        for (int i = 0; i < dc_src->mime_count; i++) {
            zwlr_data_control_offer_v1_send_offer(ores, dc_src->mimes[i]);
        }
    }
    return ores;
}

static void send_dc_selection_to_device(struct swm_dc_device *dd) {
    if (!dd || !dd->resource || !dd->server) return;
    struct swm_server *s = dd->server;
    if (!swm_data_control_can_deliver(s)) {
        zwlr_data_control_device_v1_send_selection(dd->resource, NULL);
        return;
    }
    if (s->selection_source && s->selection_source->resource) {
        struct wl_resource *ores = create_dc_offer(dd, s->selection_source, NULL, NULL);
        zwlr_data_control_device_v1_send_selection(dd->resource, ores);
    } else if (s->dc_selection_source && s->dc_selection_source->resource) {
        struct wl_resource *ores = create_dc_offer(dd, NULL, NULL, s->dc_selection_source);
        zwlr_data_control_device_v1_send_selection(dd->resource, ores);
    } else {
        zwlr_data_control_device_v1_send_selection(dd->resource, NULL);
    }
}

static void send_dc_primary_to_device(struct swm_dc_device *dd) {
    if (!dd || !dd->resource || !dd->server) return;
    if (wl_resource_get_version(dd->resource) < 2) return;
    struct swm_server *s = dd->server;
    if (!swm_data_control_can_deliver(s)) {
        zwlr_data_control_device_v1_send_primary_selection(dd->resource, NULL);
        return;
    }
    if (s->primary_source && s->primary_source->resource) {
        struct wl_resource *ores = create_dc_offer(dd, NULL, s->primary_source, NULL);
        zwlr_data_control_device_v1_send_primary_selection(dd->resource, ores);
    } else if (s->dc_primary_source && s->dc_primary_source->resource) {
        struct wl_resource *ores = create_dc_offer(dd, NULL, NULL, s->dc_primary_source);
        zwlr_data_control_device_v1_send_primary_selection(dd->resource, ores);
    } else {
        zwlr_data_control_device_v1_send_primary_selection(dd->resource, NULL);
    }
}

static void broadcast_dc_selection(struct swm_server *s) {
    if (!s) return;
    struct swm_dc_device *dd;
    wl_list_for_each(dd, &s->data_control_devices, link) {
        send_dc_selection_to_device(dd);
    }
}

static void broadcast_dc_primary(struct swm_server *s) {
    if (!s) return;
    struct swm_dc_device *dd;
    wl_list_for_each(dd, &s->data_control_devices, link) {
        send_dc_primary_to_device(dd);
    }
}

void swm_data_control_on_lock_change(struct swm_server *s, bool locked) {
    if (!s) return;
    (void)locked;
    broadcast_dc_selection(s);
    broadcast_dc_primary(s);
}

static void dc_source_resource_destroy(struct wl_resource *res) {
    struct swm_data_control_source *src = wl_resource_get_user_data(res);
    if (!src) return;
    struct swm_server *s = src->server;

    struct swm_data_offer *wlo, *wlo_tmp;
    wl_list_for_each_safe(wlo, wlo_tmp, &src->wl_offers, link) {
        wlo->dc_source = NULL;
        wl_list_remove(&wlo->link);
        wl_list_init(&wlo->link);
    }
    struct swm_primary_offer *pso, *pso_tmp;
    wl_list_for_each_safe(pso, pso_tmp, &src->ps_offers, link) {
        pso->dc_source = NULL;
        wl_list_remove(&pso->link);
        wl_list_init(&pso->link);
    }
    struct swm_dc_offer *dco, *dco_tmp;
    wl_list_for_each_safe(dco, dco_tmp, &src->dc_offers, link) {
        dco->dc_source = NULL;
        wl_list_remove(&dco->link);
        wl_list_init(&dco->link);
    }

    if (s && s->dc_selection_source == src) {
        s->dc_selection_source = NULL;
        if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
            swm_data_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
        } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
            swm_data_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
        }
        broadcast_dc_selection(s);
    }
    if (s && s->dc_primary_source == src) {
        s->dc_primary_source = NULL;
        if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
        } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
        }
        broadcast_dc_primary(s);
    }

    for (int i = 0; i < src->mime_count; i++) {
        free(src->mimes[i]);
    }
    free(src);
}

static void dc_source_offer(struct wl_client *c, struct wl_resource *r, const char *mime_type) {
    (void)c;
    struct swm_data_control_source *src = wl_resource_get_user_data(r);
    if (!src) return;
    if (src->used) {
        wl_resource_post_error(r, ZWLR_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER,
                               "offer called on already-set data control source");
        return;
    }
    if (!swm_data_mime_valid(mime_type) || src->mime_count >= SWM_MAX_MIMES) return;
    for (int i = 0; i < src->mime_count; i++) {
        if (strcmp(src->mimes[i], mime_type) == 0) return;
    }
    char *dup = strdup(mime_type);
    if (dup) {
        src->mimes[src->mime_count++] = dup;
    }
}

static void dc_source_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_data_control_source_v1_interface dc_source_impl = {
    .offer = dc_source_offer,
    .destroy = dc_source_destroy,
};

static void dc_device_resource_destroy(struct wl_resource *res) {
    struct swm_dc_device *dd = wl_resource_get_user_data(res);
    if (!dd) return;
    wl_list_remove(&dd->link);
    free(dd);
}

static void dc_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *source_res) {
    (void)client;
    struct swm_dc_device *dd = wl_resource_get_user_data(res);
    if (!dd || !dd->server) return;
    struct swm_server *s = dd->server;

    struct swm_data_control_source *next = source_res ? wl_resource_get_user_data(source_res) : NULL;
    if (next && next->used) {
        wl_resource_post_error(res, ZWLR_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source already used");
        return;
    }
    if (!swm_data_control_can_deliver(s)) {
        if (source_res) {
            zwlr_data_control_source_v1_send_cancelled(source_res);
        }
        return;
    }
    if (next) next->used = true;

    if (s->selection_source && s->selection_source->resource) {
        wl_data_source_send_cancelled(s->selection_source->resource);
    }
    if (s->dc_selection_source && s->dc_selection_source != next &&
        s->dc_selection_source->resource) {
        zwlr_data_control_source_v1_send_cancelled(s->dc_selection_source->resource);
    }
    s->selection_source = NULL;
    s->dc_selection_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
    broadcast_dc_selection(s);
}

static void dc_device_set_primary_selection(struct wl_client *client, struct wl_resource *res,
                                            struct wl_resource *source_res) {
    (void)client;
    struct swm_dc_device *dd = wl_resource_get_user_data(res);
    if (!dd || !dd->server) return;
    struct swm_server *s = dd->server;

    struct swm_data_control_source *next = source_res ? wl_resource_get_user_data(source_res) : NULL;
    if (next && next->used) {
        wl_resource_post_error(res, ZWLR_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source already used");
        return;
    }
    if (!swm_data_control_can_deliver(s)) {
        if (source_res) {
            zwlr_data_control_source_v1_send_cancelled(source_res);
        }
        return;
    }
    if (next) next->used = true;

    if (s->primary_source && s->primary_source->resource) {
        zwp_primary_selection_source_v1_send_cancelled(s->primary_source->resource);
    }
    if (s->dc_primary_source && s->dc_primary_source != next &&
        s->dc_primary_source->resource) {
        zwlr_data_control_source_v1_send_cancelled(s->dc_primary_source->resource);
    }
    s->primary_source = NULL;
    s->dc_primary_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
    broadcast_dc_primary(s);
}

static void dc_device_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_data_control_device_v1_interface dc_device_impl = {
    .set_selection = dc_device_set_selection,
    .destroy = dc_device_destroy,
    .set_primary_selection = dc_device_set_primary_selection,
};

static void dc_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct wl_resource *sres = wl_resource_create(client, &zwlr_data_control_source_v1_interface,
                                                  1, id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_data_control_source *src = calloc(1, sizeof(*src));
    if (!src) {
        wl_resource_destroy(sres);
        wl_client_post_no_memory(client);
        return;
    }
    src->server = s;
    src->resource = sres;
    wl_list_init(&src->wl_offers);
    wl_list_init(&src->ps_offers);
    wl_list_init(&src->dc_offers);
    wl_resource_set_implementation(sres, &dc_source_impl, src, dc_source_resource_destroy);
}

static void dc_mgr_get_device(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *seat_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat_res;
    int ver = wl_resource_get_version(res);
    struct wl_resource *dres = wl_resource_create(client, &zwlr_data_control_device_v1_interface,
                                                  ver, id);
    if (!dres) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_dc_device *dd = calloc(1, sizeof(*dd));
    if (!dd) {
        wl_resource_destroy(dres);
        wl_client_post_no_memory(client);
        return;
    }
    dd->server = s;
    dd->resource = dres;
    wl_list_insert(&s->data_control_devices, &dd->link);
    wl_resource_set_implementation(dres, &dc_device_impl, dd, dc_device_resource_destroy);

    send_dc_selection_to_device(dd);
    send_dc_primary_to_device(dd);
}

static void dc_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_data_control_manager_v1_interface dc_mgr_impl = {
    .create_data_source = dc_mgr_create_source,
    .get_data_device = dc_mgr_get_device,
    .destroy = dc_mgr_destroy,
};

static void bind_data_control_mgr(struct wl_client *client, void *data,
                                  uint32_t version, uint32_t id) {
    uint32_t v = version < 2 ? version : 2;
    struct wl_resource *res = wl_resource_create(client,
                                                 &zwlr_data_control_manager_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &dc_mgr_impl, data, NULL);
}

bool swm_data_device_init(struct swm_server *s) {
    wl_list_init(&s->data_devices);
    wl_list_init(&s->primary_devices);
    wl_list_init(&s->data_control_devices);
    s->selection_source = NULL;
    s->primary_source = NULL;
    s->dc_selection_source = NULL;
    s->dc_primary_source = NULL;
    s->data_device_mgr_global = wl_global_create(s->display, &wl_data_device_manager_interface,
                                                 3, s, bind_data_device_mgr);
    s->primary_selection_global = wl_global_create(s->display,
                                                   &zwp_primary_selection_device_manager_v1_interface,
                                                   1, s, bind_primary_selection_mgr);
    s->data_control_global = wl_global_create(s->display,
                                              &zwlr_data_control_manager_v1_interface,
                                              2, s, bind_data_control_mgr);
    return s->data_device_mgr_global && s->primary_selection_global && s->data_control_global;
}
