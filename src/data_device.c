#define _GNU_SOURCE
#include "server.h"
#include "primary-selection-unstable-v1-server-protocol.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#define SWM_MAX_MIMES    32
#define SWM_MAX_MIME_LEN 128

struct swm_data_source {
    struct swm_server *server;
    struct wl_resource *resource;
    char *mimes[SWM_MAX_MIMES];
    int mime_count;
    struct wl_list offers; /* struct swm_data_offer */
};

struct swm_data_offer {
    struct swm_data_source *source;
    struct wl_resource *resource;
    struct wl_list link; /* source->offers */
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

/* ---------- wl_data_offer ---------- */

static void offer_resource_destroy(struct wl_resource *res) {
    struct swm_data_offer *offer = wl_resource_get_user_data(res);
    if (!offer) return;
    wl_list_remove(&offer->link);
    free(offer);
}

static void offer_accept(struct wl_client *c, struct wl_resource *r,
                         uint32_t serial, const char *mime) {
    (void)c; (void)r; (void)serial; (void)mime;
}

static void offer_receive(struct wl_client *c, struct wl_resource *r,
                          const char *mime, int32_t fd) {
    struct swm_data_offer *offer = wl_resource_get_user_data(r);
    if (offer && offer->source && offer->source->resource && offer->source->server && mime &&
        client_has_seat_focus(offer->source->server, c)) {
        wl_data_source_send_send(offer->source->resource, mime, fd);
    }
    /* Wayland duplicated the fd when transmitting; compositor must close its copy */
    close(fd);
}

static void offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void offer_finish(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}

static void offer_set_actions(struct wl_client *c, struct wl_resource *r,
                              uint32_t dnd_actions, uint32_t preferred_action) {
    (void)c; (void)r; (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = offer_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

/* ---------- wl_data_source ---------- */

static void send_selection_to_device(struct swm_data_device *dd, struct swm_data_source *src) {
    if (!dd || !dd->resource) return;
    if (!src) {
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
    offer->source = src;
    offer->resource = offer_res;
    wl_list_insert(&src->offers, &offer->link);
    wl_resource_set_implementation(offer_res, &data_offer_impl, offer, offer_resource_destroy);

    wl_data_device_send_data_offer(dd->resource, offer_res);
    for (int i = 0; i < src->mime_count; i++) {
        wl_data_offer_send_offer(offer_res, src->mimes[i]);
    }
    wl_data_device_send_selection(dd->resource, offer_res);
}

void swm_data_send_selection(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return;
    struct swm_data_device *dd;
    wl_list_for_each(dd, &s->data_devices, link) {
        if (wl_resource_get_client(dd->resource) == client) {
            send_selection_to_device(dd, s->selection_source);
        }
    }
}

static void source_resource_destroy(struct wl_resource *res) {
    struct swm_data_source *src = wl_resource_get_user_data(res);
    if (!src) return;

    /* Detach every outstanding wl_data_offer so none hold a dangling source pointer */
    struct swm_data_offer *offer, *tmp;
    wl_list_for_each_safe(offer, tmp, &src->offers, link) {
        offer->source = NULL;
        wl_list_remove(&offer->link);
        wl_list_init(&offer->link);
    }

    struct swm_server *s = src->server;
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
    (void)c; (void)r; (void)actions;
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

static void device_start_drag(struct wl_client *c, struct wl_resource *r,
                              struct wl_resource *source, struct wl_resource *origin,
                              struct wl_resource *icon, uint32_t serial) {
    (void)c; (void)r; (void)source; (void)origin; (void)icon; (void)serial;
    if (source) {
        wl_data_source_send_cancelled(source);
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
    if (s->selection_source == next) return;

    if (s->selection_source && s->selection_source->resource) {
        wl_data_source_send_cancelled(s->selection_source->resource);
    }
    s->selection_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_data_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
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
        send_selection_to_device(dd, s->selection_source);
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
};

struct swm_primary_offer {
    struct swm_primary_source *source;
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
    if (off->source) {
        wl_list_remove(&off->link);
        off->source = NULL;
    }
    free(off);
}

static void ps_offer_receive(struct wl_client *client, struct wl_resource *res,
                             const char *mime_type, int32_t fd) {
    struct swm_primary_offer *off = wl_resource_get_user_data(res);
    if (!off || !off->source || !off->source->resource || !off->source->server ||
        !mime_type || !client_has_seat_focus(off->source->server, client)) {
        close(fd);
        return;
    }
    zwp_primary_selection_source_v1_send_send(off->source->resource, mime_type, fd);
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

static void send_primary_to_device(struct swm_primary_device *pd, struct swm_primary_source *src) {
    if (!pd || !pd->resource) return;
    if (!src || !src->resource || src->mime_count == 0) {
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
    off->source = src;
    off->resource = ores;
    wl_list_insert(&src->offers, &off->link);
    wl_resource_set_implementation(ores, &ps_offer_impl, off, ps_offer_resource_destroy);

    zwp_primary_selection_device_v1_send_data_offer(pd->resource, ores);
    for (int i = 0; i < src->mime_count; i++) {
        zwp_primary_selection_offer_v1_send_offer(ores, src->mimes[i]);
    }
    zwp_primary_selection_device_v1_send_selection(pd->resource, ores);
}

void swm_primary_send_selection(struct swm_server *s, struct wl_client *client) {
    if (!s || !client) return;
    struct swm_primary_device *pd;
    wl_list_for_each(pd, &s->primary_devices, link) {
        if (pd->resource && wl_resource_get_client(pd->resource) == client) {
            send_primary_to_device(pd, s->primary_source);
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
    if (src->server && src->server->primary_source == src) {
        src->server->primary_source = NULL;
        struct swm_server *s = src->server;
        if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
        } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
            swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
        }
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
    if (s->primary_source == next) return;

    if (s->primary_source && s->primary_source->resource) {
        zwp_primary_selection_source_v1_send_cancelled(s->primary_source->resource);
    }
    s->primary_source = next;

    if (s->layer_kb_focus && s->layer_kb_focus->surface && s->layer_kb_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->layer_kb_focus->surface->resource));
    } else if (s->keyboard_focus && s->keyboard_focus->surface && s->keyboard_focus->surface->resource) {
        swm_primary_send_selection(s, wl_resource_get_client(s->keyboard_focus->surface->resource));
    }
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
        send_primary_to_device(pd, s->primary_source);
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

bool swm_data_device_init(struct swm_server *s) {
    wl_list_init(&s->data_devices);
    wl_list_init(&s->primary_devices);
    s->selection_source = NULL;
    s->primary_source = NULL;
    s->data_device_mgr_global = wl_global_create(s->display, &wl_data_device_manager_interface,
                                                 3, s, bind_data_device_mgr);
    s->primary_selection_global = wl_global_create(s->display,
                                                   &zwp_primary_selection_device_manager_v1_interface,
                                                   1, s, bind_primary_selection_mgr);
    return s->data_device_mgr_global && s->primary_selection_global;
}
