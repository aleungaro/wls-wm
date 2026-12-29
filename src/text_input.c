#define _GNU_SOURCE
#include "server.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "input-method-unstable-v2-server-protocol.h"

#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

#define SWM_MAX_IME_TEXT_LEN 4096

struct swm_text_input_state {
    bool enabled;
    char *surrounding_text;
    int32_t surrounding_cursor;
    int32_t surrounding_anchor;
    bool has_surrounding;
    uint32_t change_cause;
    bool has_change_cause;
    uint32_t content_hint;
    uint32_t content_purpose;
    bool has_content_type;
    int32_t cursor_x;
    int32_t cursor_y;
    int32_t cursor_w;
    int32_t cursor_h;
    bool has_cursor_rect;
};

struct swm_text_input {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link; /* server->text_inputs */
    struct swm_surface *focused_surface;
    struct swm_text_input_state pending;
    struct swm_text_input_state current;
    uint32_t commit_serial;
};

struct swm_input_method {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_resource *kbd_grab_res;
    bool active;
    uint32_t done_serial;

    char *pending_commit_str;
    bool has_pending_commit;
    char *pending_preedit_str;
    int32_t pending_preedit_begin;
    int32_t pending_preedit_end;
    bool has_pending_preedit;
    uint32_t pending_del_before;
    uint32_t pending_del_after;
    bool has_pending_delete;
};

static char *dup_bounded_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    if (n > SWM_MAX_IME_TEXT_LEN) n = SWM_MAX_IME_TEXT_LEN;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static void ti_state_clear(struct swm_text_input_state *st) {
    if (!st) return;
    free(st->surrounding_text);
    memset(st, 0, sizeof(*st));
}

static void im_clear_pending(struct swm_input_method *im) {
    if (!im) return;
    free(im->pending_commit_str);
    im->pending_commit_str = NULL;
    im->has_pending_commit = false;
    free(im->pending_preedit_str);
    im->pending_preedit_str = NULL;
    im->pending_preedit_begin = 0;
    im->pending_preedit_end = 0;
    im->has_pending_preedit = false;
    im->pending_del_before = 0;
    im->pending_del_after = 0;
    im->has_pending_delete = false;
}

uint32_t swm_text_input_clamp_offset(int32_t offset, size_t text_len) {
    if (offset <= 0) return 0u;
    if ((size_t)offset > text_len) return (uint32_t)text_len;
    return (uint32_t)offset;
}

static void im_send_state_from_ti(struct swm_input_method *im,
                                  struct swm_text_input *ti,
                                  bool force_activate) {
    if (!im || !im->resource || !ti || !im->server || im->server->session_lock_active) {
        return;
    }
    if (force_activate || !im->active) {
        zwp_input_method_v2_send_activate(im->resource);
        im->active = true;
    }
    if (ti->current.has_surrounding && ti->current.surrounding_text) {
        size_t len = strlen(ti->current.surrounding_text);
        uint32_t cur = swm_text_input_clamp_offset(ti->current.surrounding_cursor, len);
        uint32_t anc = swm_text_input_clamp_offset(ti->current.surrounding_anchor, len);
        zwp_input_method_v2_send_surrounding_text(im->resource,
                                                  ti->current.surrounding_text, cur, anc);
    }
    if (ti->current.has_change_cause) {
        zwp_input_method_v2_send_text_change_cause(im->resource, ti->current.change_cause);
    }
    if (ti->current.has_content_type) {
        zwp_input_method_v2_send_content_type(im->resource,
                                              ti->current.content_hint,
                                              ti->current.content_purpose);
    }
    im->done_serial++;
    zwp_input_method_v2_send_done(im->resource);
}

static void im_deactivate(struct swm_server *s) {
    if (!s || !s->active_im) return;
    struct swm_input_method *im = s->active_im;
    if (im->active && im->resource) {
        im->active = false;
        zwp_input_method_v2_send_deactivate(im->resource);
        im->done_serial++;
        zwp_input_method_v2_send_done(im->resource);
    }
    im_clear_pending(im);
}

/* ---------- Public Focus & Lock Lifecycle ---------- */

bool swm_text_input_has_active_im(const struct swm_server *s) {
    return s != NULL && s->active_im != NULL;
}

bool swm_text_input_is_enabled(const struct swm_server *s) {
    return s != NULL && !s->session_lock_active &&
           s->active_text_input != NULL && s->active_text_input->current.enabled;
}

void swm_text_input_set_focus(struct swm_server *s, struct swm_surface *surf) {
    if (!s) return;
    /* Security: never route lockscreen input through an IME */
    if (s->session_lock_active) {
        surf = NULL;
    }
    if (s->text_input_focus == surf) return;

    struct swm_surface *old_surf = s->text_input_focus;
    if (old_surf) {
        if (s->active_text_input) {
            s->active_text_input->current.enabled = false;
            s->active_text_input = NULL;
            im_deactivate(s);
        }
        struct swm_text_input *ti;
        wl_list_for_each(ti, &s->text_inputs, link) {
            if (ti->focused_surface == old_surf) {
                if (ti->resource && old_surf->resource) {
                    zwp_text_input_v3_send_leave(ti->resource, old_surf->resource);
                }
                ti->focused_surface = NULL;
                ti->current.enabled = false;
            }
        }
    }

    s->text_input_focus = surf;

    if (surf && surf->resource) {
        struct wl_client *c = wl_resource_get_client(surf->resource);
        struct swm_text_input *ti;
        wl_list_for_each(ti, &s->text_inputs, link) {
            if (ti->resource && wl_resource_get_client(ti->resource) == c) {
                ti->focused_surface = surf;
                zwp_text_input_v3_send_enter(ti->resource, surf->resource);
            }
        }
    }
}

void swm_text_input_on_surface_destroy(struct swm_server *s, struct swm_surface *surf) {
    if (!s || !surf) return;
    if (s->text_input_focus == surf) {
        swm_text_input_set_focus(s, NULL);
    }
    struct swm_text_input *ti;
    wl_list_for_each(ti, &s->text_inputs, link) {
        if (ti->focused_surface == surf) {
            ti->focused_surface = NULL;
            ti->current.enabled = false;
            if (s->active_text_input == ti) {
                s->active_text_input = NULL;
                im_deactivate(s);
            }
        }
    }
}

void swm_text_input_on_lock_change(struct swm_server *s, bool locked) {
    if (!s) return;
    if (locked) {
        swm_text_input_set_focus(s, NULL);
        im_deactivate(s);
    }
}

/* ---------- zwp_text_input_v3 ---------- */

static void ti_resource_destroy(struct wl_resource *res) {
    struct swm_text_input *ti = wl_resource_get_user_data(res);
    if (!ti) return;
    struct swm_server *s = ti->server;
    if (s && s->active_text_input == ti) {
        s->active_text_input = NULL;
        im_deactivate(s);
    }
    wl_list_remove(&ti->link);
    ti_state_clear(&ti->pending);
    ti_state_clear(&ti->current);
    free(ti);
}

static void ti_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void ti_enable(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti_state_clear(&ti->pending);
    ti->pending.enabled = true;
}

static void ti_disable(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.enabled = false;
}

static void ti_set_surrounding_text(struct wl_client *c, struct wl_resource *r,
                                    const char *text, int32_t cursor, int32_t anchor) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti || !ti->server) return;
    if (!ti->server->active_im) {
        if (ti->pending.surrounding_text) {
            free(ti->pending.surrounding_text);
            ti->pending.surrounding_text = NULL;
        }
        ti->pending.surrounding_cursor = 0;
        ti->pending.surrounding_anchor = 0;
        ti->pending.has_surrounding = false;
        return;
    }
    free(ti->pending.surrounding_text);
    ti->pending.surrounding_text = dup_bounded_str(text ? text : "");
    ti->pending.surrounding_cursor = cursor;
    ti->pending.surrounding_anchor = anchor;
    ti->pending.has_surrounding = (ti->pending.surrounding_text != NULL);
}

static void ti_set_text_change_cause(struct wl_client *c, struct wl_resource *r, uint32_t cause) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.change_cause = cause;
    ti->pending.has_change_cause = true;
}

static void ti_set_content_type(struct wl_client *c, struct wl_resource *r,
                                uint32_t hint, uint32_t purpose) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.content_hint = hint;
    ti->pending.content_purpose = purpose;
    ti->pending.has_content_type = true;
}

static void ti_set_cursor_rectangle(struct wl_client *c, struct wl_resource *r,
                                    int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.cursor_x = x;
    ti->pending.cursor_y = y;
    ti->pending.cursor_w = width;
    ti->pending.cursor_h = height;
    ti->pending.has_cursor_rect = true;
}

static void im_popup_notify_rect(struct swm_server *s, struct swm_im_popup *ip);

static void ti_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct swm_text_input *ti = wl_resource_get_user_data(r);
    if (!ti || !ti->server) return;
    struct swm_server *s = ti->server;

    ti->commit_serial++;
    ti_state_clear(&ti->current);
    ti->current = ti->pending;
    memset(&ti->pending, 0, sizeof(ti->pending));

    if (s->session_lock_active || !ti->focused_surface ||
        ti->focused_surface != s->text_input_focus) {
        if (s->active_text_input == ti) {
            s->active_text_input = NULL;
            im_deactivate(s);
        }
        return;
    }

    if (ti->current.enabled) {
        bool switched = (s->active_text_input != ti);
        s->active_text_input = ti;
        if (s->active_im) {
            im_send_state_from_ti(s->active_im, ti, switched);
        }
        if (ti->current.has_cursor_rect) {
            bool any_mapped = false;
            struct swm_im_popup *ip;
            wl_list_for_each(ip, &s->im_popups, link) {
                im_popup_notify_rect(s, ip);
                if (ip->mapped) any_mapped = true;
            }
            if (any_mapped) {
                swm_schedule_redraw(s);
            }
        }
    } else if (s->active_text_input == ti) {
        s->active_text_input = NULL;
        im_deactivate(s);
    }
}

static const struct zwp_text_input_v3_interface text_input_impl = {
    .destroy = ti_destroy,
    .enable = ti_enable,
    .disable = ti_disable,
    .set_surrounding_text = ti_set_surrounding_text,
    .set_text_change_cause = ti_set_text_change_cause,
    .set_content_type = ti_set_content_type,
    .set_cursor_rectangle = ti_set_cursor_rectangle,
    .commit = ti_commit,
};

static void ti_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void ti_mgr_get_text_input(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *seat_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat_res;
    struct wl_resource *tir = wl_resource_create(client, &zwp_text_input_v3_interface, 1, id);
    if (!tir) {
        wl_client_post_no_memory(client);
        return;
    }
    struct swm_text_input *ti = calloc(1, sizeof(*ti));
    if (!ti) {
        wl_resource_destroy(tir);
        wl_client_post_no_memory(client);
        return;
    }
    ti->server = s;
    ti->resource = tir;
    wl_list_insert(&s->text_inputs, &ti->link);
    wl_resource_set_implementation(tir, &text_input_impl, ti, ti_resource_destroy);

    /* If this client already owns the focused surface, send enter immediately */
    if (!s->session_lock_active && s->text_input_focus && s->text_input_focus->resource &&
        wl_resource_get_client(s->text_input_focus->resource) == client) {
        ti->focused_surface = s->text_input_focus;
        zwp_text_input_v3_send_enter(tir, s->text_input_focus->resource);
    }
}

static const struct zwp_text_input_manager_v3_interface text_input_mgr_impl = {
    .destroy = ti_mgr_destroy,
    .get_text_input = ti_mgr_get_text_input,
};

static void bind_text_input_mgr(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client,
                                                 &zwp_text_input_manager_v3_interface,
                                                 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &text_input_mgr_impl, data, NULL);
}

/* ---------- zwp_input_method_v2 ---------- */

static void im_popup_notify_rect(struct swm_server *s, struct swm_im_popup *ip) {
    if (!s || !ip || !ip->resource) return;
    if (s->active_text_input && s->active_text_input->current.has_cursor_rect) {
        const struct swm_text_input_state *st = &s->active_text_input->current;
        zwp_input_popup_surface_v2_send_text_input_rectangle(ip->resource,
                                                             st->cursor_x, st->cursor_y,
                                                             st->cursor_w, st->cursor_h);
    }
}

void swm_im_popup_commit(struct swm_im_popup *ip) {
    if (!ip || !ip->server || !ip->surface) return;
    ip->mapped = ip->surface->has_buffer;
    swm_schedule_redraw(ip->server);
}

void swm_im_popup_on_wl_destroy(struct swm_im_popup *ip) {
    if (!ip) return;
    ip->surface = NULL;
    ip->mapped = false;
    if (ip->server) swm_schedule_redraw(ip->server);
}

bool swm_im_popup_get_rect(const struct swm_im_popup *ip,
                           double *out_x, double *out_y,
                           struct swm_surface **out_surf) {
    if (!ip || !ip->mapped || !ip->surface || !ip->server) return false;
    struct swm_server *s = ip->server;
    double px = 0.0, py = 0.0;
    if (s->active_text_input && s->active_text_input->focused_surface) {
        struct swm_surface *fs = s->active_text_input->focused_surface;
        if (fs->view) {
            const struct swm_view *v = fs->view;
            if (v->fullscreen) {
                px = 0.0; py = 0.0;
            } else if (v->floating) {
                px = v->x; py = v->y;
            } else if (v->column && v->column->ws) {
                double ws_y = (double)v->column->ws->index * s->layout.viewport_h - s->layout.cam_y.pos;
                px = v->x - v->column->ws->cam_x.pos;
                py = v->y + ws_y;
            } else {
                px = v->x; py = v->y;
            }
        } else if (fs->layer_surface) {
            px = fs->layer_surface->x;
            py = fs->layer_surface->y;
        }
        if (s->active_text_input->current.has_cursor_rect) {
            px += (double)s->active_text_input->current.cursor_x;
            py += (double)s->active_text_input->current.cursor_y +
                  (double)s->active_text_input->current.cursor_h;
        }
    }
    if (out_x) *out_x = px;
    if (out_y) *out_y = py;
    if (out_surf) *out_surf = ip->surface;
    return true;
}

static void im_popup_resource_destroy(struct wl_resource *res) {
    struct swm_im_popup *ip = wl_resource_get_user_data(res);
    if (!ip) return;
    struct swm_server *s = ip->server;
    if (ip->surface && ip->surface->im_popup == ip) {
        ip->surface->im_popup = NULL;
    }
    wl_list_remove(&ip->link);
    free(ip);
    if (s) swm_schedule_redraw(s);
}

static void im_popup_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_input_popup_surface_v2_interface im_popup_impl = {
    .destroy = im_popup_destroy,
};

static void im_kbd_grab_resource_destroy(struct wl_resource *res) {
    struct swm_input_method *im = wl_resource_get_user_data(res);
    if (im && im->kbd_grab_res == res) {
        im->kbd_grab_res = NULL;
    }
}

static void im_kbd_grab_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_input_method_keyboard_grab_v2_interface im_kbd_grab_impl = {
    .release = im_kbd_grab_release,
};

static void im_resource_destroy(struct wl_resource *res) {
    struct swm_input_method *im = wl_resource_get_user_data(res);
    if (!im) return;
    if (im->kbd_grab_res) {
        wl_resource_set_user_data(im->kbd_grab_res, NULL);
        im->kbd_grab_res = NULL;
    }
    if (im->server) {
        struct swm_im_popup *ip;
        wl_list_for_each(ip, &im->server->im_popups, link) {
            if (ip->im == im) {
                ip->im = NULL;
                ip->mapped = false;
            }
        }
        if (im->server->active_im == im) {
            im->server->active_im = NULL;
        }
    }
    im_clear_pending(im);
    free(im);
}

static void im_commit_string(struct wl_client *c, struct wl_resource *r, const char *text) {
    (void)c;
    struct swm_input_method *im = wl_resource_get_user_data(r);
    if (!im) return;
    free(im->pending_commit_str);
    im->pending_commit_str = dup_bounded_str(text ? text : "");
    im->has_pending_commit = (im->pending_commit_str != NULL);
}

static void im_set_preedit_string(struct wl_client *c, struct wl_resource *r,
                                  const char *text, int32_t cursor_begin, int32_t cursor_end) {
    (void)c;
    struct swm_input_method *im = wl_resource_get_user_data(r);
    if (!im) return;
    free(im->pending_preedit_str);
    im->pending_preedit_str = dup_bounded_str(text ? text : "");
    im->pending_preedit_begin = cursor_begin;
    im->pending_preedit_end = cursor_end;
    im->has_pending_preedit = (im->pending_preedit_str != NULL);
}

static void im_delete_surrounding_text(struct wl_client *c, struct wl_resource *r,
                                       uint32_t before_length, uint32_t after_length) {
    (void)c;
    struct swm_input_method *im = wl_resource_get_user_data(r);
    if (!im) return;
    im->pending_del_before = before_length;
    im->pending_del_after = after_length;
    im->has_pending_delete = true;
}

static void im_commit(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c;
    struct swm_input_method *im = wl_resource_get_user_data(r);
    if (!im || !im->server) return;
    struct swm_server *s = im->server;

    if (s->active_im == im && !s->session_lock_active &&
        s->active_text_input && s->active_text_input->resource &&
        s->active_text_input->current.enabled && serial == im->done_serial) {
        struct swm_text_input *ti = s->active_text_input;
        if (im->has_pending_preedit) {
            zwp_text_input_v3_send_preedit_string(ti->resource,
                                                  im->pending_preedit_str,
                                                  im->pending_preedit_begin,
                                                  im->pending_preedit_end);
        }
        if (im->has_pending_commit) {
            zwp_text_input_v3_send_commit_string(ti->resource, im->pending_commit_str);
        }
        if (im->has_pending_delete) {
            zwp_text_input_v3_send_delete_surrounding_text(ti->resource,
                                                           im->pending_del_before,
                                                           im->pending_del_after);
        }
        zwp_text_input_v3_send_done(ti->resource, ti->commit_serial);
    }

    im_clear_pending(im);
}

static void im_get_input_popup_surface(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface_res) {
    struct swm_input_method *im = wl_resource_get_user_data(res);
    struct swm_surface *surf = surface_res ? wl_resource_get_user_data(surface_res) : NULL;
    if (surf && swm_surface_has_role(surf)) {
        wl_resource_post_error(res, ZWP_INPUT_METHOD_V2_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }
    struct wl_resource *pr = wl_resource_create(client, &zwp_input_popup_surface_v2_interface,
                                                1, id);
    if (!pr) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!im || !im->server || !surf) {
        wl_resource_set_implementation(pr, &im_popup_impl, NULL, NULL);
        return;
    }
    struct swm_im_popup *ip = calloc(1, sizeof(*ip));
    if (!ip) {
        wl_resource_destroy(pr);
        wl_client_post_no_memory(client);
        return;
    }
    ip->server = im->server;
    ip->im = im;
    ip->surface = surf;
    ip->resource = pr;
    surf->im_popup = ip;
    wl_list_insert(im->server->im_popups.prev, &ip->link);
    wl_resource_set_implementation(pr, &im_popup_impl, ip, im_popup_resource_destroy);
    im_popup_notify_rect(im->server, ip);
}

static void im_grab_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct swm_input_method *im = wl_resource_get_user_data(res);
    struct wl_resource *kr = wl_resource_create(client,
                                                &zwp_input_method_keyboard_grab_v2_interface,
                                                1, id);
    if (!kr) {
        wl_client_post_no_memory(client);
        return;
    }
    if (im && im->kbd_grab_res) {
        wl_resource_set_user_data(im->kbd_grab_res, NULL);
    }
    if (im) {
        im->kbd_grab_res = kr;
    }
    wl_resource_set_implementation(kr, &im_kbd_grab_impl, im, im_kbd_grab_resource_destroy);
    if (im && im->server) {
        struct swm_server *s = im->server;
        if (s->xkb_keymap_fd >= 0) {
            zwp_input_method_keyboard_grab_v2_send_keymap(kr, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                                          s->xkb_keymap_fd, s->xkb_keymap_size);
        }
        int rate = s->config.repeat_rate > 0 ? s->config.repeat_rate : 35;
        int delay = s->config.repeat_delay > 0 ? s->config.repeat_delay : 250;
        zwp_input_method_keyboard_grab_v2_send_repeat_info(kr, rate, delay);
    }
}

bool swm_text_input_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state) {
    if (!s || !s->active_im || !s->active_im->kbd_grab_res || s->session_lock_active) {
        return false;
    }
    uint32_t serial = wl_display_next_serial(s->display);
    zwp_input_method_keyboard_grab_v2_send_key(s->active_im->kbd_grab_res,
                                               serial, time_ms, key, state);
    return true;
}

bool swm_text_input_send_modifiers(struct swm_server *s) {
    if (!s || !s->active_im || !s->active_im->kbd_grab_res || s->session_lock_active) {
        return false;
    }
    uint32_t serial = wl_display_next_serial(s->display);
    zwp_input_method_keyboard_grab_v2_send_modifiers(s->active_im->kbd_grab_res, serial,
                                                     s->mods_depressed, s->mods_latched,
                                                     s->mods_locked, s->mods_group);
    return true;
}

void swm_text_input_broadcast_keymap(struct swm_server *s) {
    if (!s || !s->active_im || !s->active_im->kbd_grab_res) return;
    struct wl_resource *kr = s->active_im->kbd_grab_res;
    if (s->xkb_keymap_fd >= 0) {
        zwp_input_method_keyboard_grab_v2_send_keymap(kr, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                                      s->xkb_keymap_fd, s->xkb_keymap_size);
    }
    int rate = s->config.repeat_rate > 0 ? s->config.repeat_rate : 35;
    int delay = s->config.repeat_delay > 0 ? s->config.repeat_delay : 250;
    zwp_input_method_keyboard_grab_v2_send_repeat_info(kr, rate, delay);
}

static void im_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_input_method_v2_interface input_method_impl = {
    .commit_string = im_commit_string,
    .set_preedit_string = im_set_preedit_string,
    .delete_surrounding_text = im_delete_surrounding_text,
    .commit = im_commit,
    .get_input_popup_surface = im_get_input_popup_surface,
    .grab_keyboard = im_grab_keyboard,
    .destroy = im_destroy,
};

static void im_mgr_get_input_method(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *seat_res, uint32_t id) {
    struct swm_server *s = wl_resource_get_user_data(res);
    (void)seat_res;
    struct wl_resource *imr = wl_resource_create(client, &zwp_input_method_v2_interface, 1, id);
    if (!imr) {
        wl_client_post_no_memory(client);
        return;
    }
    /* Only one active input method per seat; reject second concurrent client cleanly */
    if (!s || s->active_im != NULL) {
        wl_resource_set_implementation(imr, &input_method_impl, NULL, NULL);
        zwp_input_method_v2_send_unavailable(imr);
        return;
    }
    struct swm_input_method *im = calloc(1, sizeof(*im));
    if (!im) {
        wl_resource_destroy(imr);
        wl_client_post_no_memory(client);
        return;
    }
    im->server = s;
    im->resource = imr;
    s->active_im = im;
    wl_resource_set_implementation(imr, &input_method_impl, im, im_resource_destroy);

    if (!s->session_lock_active && s->active_text_input && s->active_text_input->current.enabled) {
        im_send_state_from_ti(im, s->active_text_input, true);
    }
}

static void im_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwp_input_method_manager_v2_interface input_method_mgr_impl = {
    .get_input_method = im_mgr_get_input_method,
    .destroy = im_mgr_destroy,
};

static void bind_input_method_mgr(struct wl_client *client, void *data,
                                  uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client,
                                                 &zwp_input_method_manager_v2_interface,
                                                 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &input_method_mgr_impl, data, NULL);
}

bool swm_text_input_init(struct swm_server *s) {
    wl_list_init(&s->text_inputs);
    wl_list_init(&s->im_popups);
    s->active_im = NULL;
    s->text_input_focus = NULL;
    s->active_text_input = NULL;
    s->text_input_global = wl_global_create(s->display,
                                            &zwp_text_input_manager_v3_interface,
                                            1, s, bind_text_input_mgr);
    s->input_method_global = wl_global_create(s->display,
                                              &zwp_input_method_manager_v2_interface,
                                              1, s, bind_input_method_mgr);
    return s->text_input_global && s->input_method_global;
}
