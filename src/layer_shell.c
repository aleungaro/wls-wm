#include "server.h"
#include "wlr-layer-shell-unstable-v1-server-protocol.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int32_t clamp_margin(int32_t m) {
    if (m < -SWM_MAX_BUFFER_DIM) return -SWM_MAX_BUFFER_DIM;
    if (m > SWM_MAX_BUFFER_DIM) return SWM_MAX_BUFFER_DIM;
    return m;
}

static bool layer_allows_exclusive_kb(const struct swm_layer_surface *ls) {
    if (!ls || !ls->surface) return false;
    /* Per wlr-layer-shell spec, EXCLUSIVE keyboard focus is only valid on TOP & OVERLAY */
    if (ls->layer != ZWLR_LAYER_SHELL_V1_LAYER_TOP &&
        ls->layer != ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        return false;
    }
    /* Reject tiny (< 16x16) surfaces from silently trapping EXCLUSIVE keyboard focus (WS5) */
    if (ls->w < 16.0 || ls->h < 16.0 ||
        ls->surface->width < 16 || ls->surface->height < 16) {
        return false;
    }
    return true;
}

static void layer_surface_configure(struct swm_layer_surface *ls, uint32_t w, uint32_t h) {
    if (!ls || !ls->resource) return;
    if (ls->configured && ls->last_cfg_w == w && ls->last_cfg_h == h) {
        return;
    }
    ls->configured = true;
    ls->last_cfg_w = w;
    ls->last_cfg_h = h;
    uint32_t serial = wl_display_next_serial(ls->server->display);
    zwlr_layer_surface_v1_send_configure(ls->resource, serial, w, h);
}

static void arrange_layer_group(struct swm_server *s, const char *target_output,
                                double vw, double vh, double scale,
                                double *out_left, double *out_right,
                                double *out_top, double *out_bottom) {
    double left = 0.0, right = 0.0, top = 0.0, bottom = 0.0;

    /* Arrange in 4 layers (top/bottom exclusive zones shrink usable work area) */
    for (uint32_t layer = 0; layer <= 3; layer++) {
        struct swm_layer_surface *ls;
        wl_list_for_each(ls, &s->layer_surfaces, link) {
            if (ls->layer != layer) continue;
            if (target_output == NULL) {
                if (ls->output_name[0] != '\0') continue;
            } else {
                if (strcmp(ls->output_name, target_output) != 0) continue;
            }

            double bx = (ls->exclusive_zone == -1) ? 0.0 : left;
            double by = (ls->exclusive_zone == -1) ? 0.0 : top;
            double bw = (ls->exclusive_zone == -1) ? vw : (vw - left - right);
            double bh = (ls->exclusive_zone == -1) ? vh : (vh - top - bottom);
            if (bw < 1.0) bw = 1.0;
            if (bh < 1.0) bh = 1.0;

            uint32_t a = ls->anchor;
            bool a_l = (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) != 0;
            bool a_r = (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) != 0;
            bool a_t = (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) != 0;
            bool a_b = (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) != 0;

            double w = (ls->req_w > 0) ? (double)ls->req_w : ((a_l && a_r) ? (bw - ls->margin_left - ls->margin_right) : bw * 0.5);
            double h = (ls->req_h > 0) ? (double)ls->req_h : ((a_t && a_b) ? (bh - ls->margin_top - ls->margin_bottom) : bh * 0.5);
            if (w < 1.0) w = 1.0;
            if (h < 1.0) h = 1.0;
            if (w > (double)SWM_MAX_BUFFER_DIM) w = (double)SWM_MAX_BUFFER_DIM;
            if (h > (double)SWM_MAX_BUFFER_DIM) h = (double)SWM_MAX_BUFFER_DIM;

            double x = bx + (bw - w) * 0.5;
            if (a_l && !a_r) x = bx + ls->margin_left;
            else if (a_r && !a_l) x = bx + bw - w - ls->margin_right;
            else if (a_l && a_r) x = bx + ls->margin_left;

            double y = by + (bh - h) * 0.5;
            if (a_t && !a_b) y = by + ls->margin_top;
            else if (a_b && !a_t) y = by + bh - h - ls->margin_bottom;
            else if (a_t && a_b) y = by + ls->margin_top;

            ls->x = swm_snap_px(x, scale);
            ls->y = swm_snap_px(y, scale);
            ls->w = swm_snap_px(w, scale);
            ls->h = swm_snap_px(h, scale);

            /* Reserve exclusive zone ONLY for mapped shelves (clamped <= 40% viewport) */
            if (ls->mapped && ls->exclusive_zone > 0) {
                double ez = (double)ls->exclusive_zone;
                double max_v = vh * 0.4;
                double max_h = vw * 0.4;
                if (a_t && !a_b && (!a_l || a_r)) {
                    top += ez + (ls->margin_top > 0 ? ls->margin_top : 0);
                    if (top > max_v) top = max_v;
                } else if (a_b && !a_t && (!a_l || a_r)) {
                    bottom += ez + (ls->margin_bottom > 0 ? ls->margin_bottom : 0);
                    if (bottom > max_v) bottom = max_v;
                } else if (a_l && !a_r && (!a_t || a_b)) {
                    left += ez + (ls->margin_left > 0 ? ls->margin_left : 0);
                    if (left > max_h) left = max_h;
                } else if (a_r && !a_l && (!a_t || a_b)) {
                    right += ez + (ls->margin_right > 0 ? ls->margin_right : 0);
                    if (right > max_h) right = max_h;
                }
            }

            layer_surface_configure(ls, (uint32_t)round(ls->w), (uint32_t)round(ls->h));
        }
    }

    if (out_left)   *out_left = left;
    if (out_right)  *out_right = right;
    if (out_top)    *out_top = top;
    if (out_bottom) *out_bottom = bottom;
}

void swm_layer_arrange(struct swm_server *s) {
    if (!s) return;
    struct swm_layout *l = &s->layout;
    double left = 0.0, right = 0.0, top = 0.0, bottom = 0.0;

    arrange_layer_group(s, NULL, l->viewport_w, l->viewport_h, l->scale,
                        &left, &right, &top, &bottom);

    /* Independently arrange layer surfaces targeting secondary wl_output heads */
    for (int i = 0; i < s->output_head_count; i++) {
        const struct swm_output_head *h = &s->output_heads[i];
        if (!h->enabled || h->name[0] == '\0') continue;
        double hsc = h->scale > 0.0 ? h->scale : (l->scale > 0.0 ? l->scale : 1.0);
        double hvw = l->viewport_w;
        double hvh = l->viewport_h;
        if (h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count &&
            h->modes[h->current_mode_idx].width > 0 && h->modes[h->current_mode_idx].height > 0) {
            hvw = (double)h->modes[h->current_mode_idx].width / hsc;
            hvh = (double)h->modes[h->current_mode_idx].height / hsc;
        }
        arrange_layer_group(s, h->name, hvw, hvh, hsc, NULL, NULL, NULL, NULL);
    }

    bool struts_changed = (fabs(l->strut_top - top) > 0.5 ||
                           fabs(l->strut_bottom - bottom) > 0.5 ||
                           fabs(l->strut_left - left) > 0.5 ||
                           fabs(l->strut_right - right) > 0.5);
    l->strut_top = top;
    l->strut_bottom = bottom;
    l->strut_left = left;
    l->strut_right = right;

    if (struts_changed) {
        swm_layout_recompute(l);
        swm_configure_all_views(s);
    }
}

void swm_layer_surface_commit(struct swm_layer_surface *ls) {
    if (!ls || !ls->surface) return;
    struct swm_server *s = ls->server;

    bool state_changed = ls->pending_dirty;
    if (ls->pending_dirty) {
        ls->layer = ls->pending_layer;
        ls->anchor = ls->pending_anchor;
        ls->req_w = ls->pending_req_w;
        ls->req_h = ls->pending_req_h;
        ls->exclusive_zone = ls->pending_exclusive_zone;
        ls->margin_top = ls->pending_margin_top;
        ls->margin_right = ls->pending_margin_right;
        ls->margin_bottom = ls->pending_margin_bottom;
        ls->margin_left = ls->pending_margin_left;
        ls->kb_interactivity = ls->pending_kb_interactivity;
        ls->pending_dirty = false;
    }

    if (!ls->configured) {
        swm_layer_arrange(s);
    }

    bool mapped_changed = false;
    if (ls->surface->has_buffer && !ls->mapped) {
        ls->mapped = true;
        mapped_changed = true;
    } else if (!ls->surface->has_buffer && ls->mapped) {
        ls->mapped = false;
        mapped_changed = true;
        if (s->layer_kb_focus == ls) {
            swm_seat_set_layer_keyboard_focus(s, NULL);
        }
    }

    if (state_changed || mapped_changed) {
        swm_layer_arrange(s);
    }

    if (ls->mapped &&
        ls->kb_interactivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
        layer_allows_exclusive_kb(ls)) {
        swm_seat_set_layer_keyboard_focus(s, ls);
    } else if (s->layer_kb_focus == ls &&
               (!ls->mapped ||
                ls->kb_interactivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE ||
                (ls->kb_interactivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
                 !layer_allows_exclusive_kb(ls)))) {
        swm_seat_set_layer_keyboard_focus(s, NULL);
    }
}

struct swm_layer_surface *swm_layer_surface_at(struct swm_server *s, double x, double y,
                                               double *out_sx, double *out_sy) {
    /* Search top-to-bottom layers: OVERLAY (3), TOP (2) above windows, then BOTTOM (1), BG (0) */
    const uint32_t order[4] = { 3, 2, 1, 0 };
    for (int i = 0; i < 4; i++) {
        struct swm_layer_surface *ls;
        wl_list_for_each(ls, &s->layer_surfaces, link) {
            if (!ls->mapped || !ls->surface || ls->layer != order[i]) continue;
            if (ls->output_name[0] != '\0') continue;
            if (x >= ls->x && x <= ls->x + ls->w && y >= ls->y && y <= ls->y + ls->h) {
                double sx = x - ls->x;
                double sy = y - ls->y;
                if (!swm_surface_contains_input_point(ls->surface, sx, sy)) {
                    continue;
                }
                if (out_sx) *out_sx = sx;
                if (out_sy) *out_sy = sy;
                return ls;
            }
        }
    }
    return NULL;
}

/* ---------- zwlr_layer_surface_v1 requests ---------- */

static void ls_resource_destroy(struct wl_resource *res) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(res);
    if (!ls) return;
    struct swm_server *s = ls->server;
    if (s->layer_kb_focus == ls) {
        swm_seat_set_layer_keyboard_focus(s, NULL);
    }
    if (s->layer_ptr_focus == ls) {
        s->layer_ptr_focus = NULL;
    }
    swm_popups_dismiss_for_layer(s, ls);
    if (ls->surface) {
        ls->surface->layer_surface = NULL;
    }
    wl_list_remove(&ls->link);
    free(ls->namespace);
    free(ls);
    swm_layer_arrange(s);
    swm_schedule_redraw(s);
}

static void ls_set_size(struct wl_client *c, struct wl_resource *r, uint32_t w, uint32_t h) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    ls->pending_req_w = w > (uint32_t)SWM_MAX_BUFFER_DIM ? (uint32_t)SWM_MAX_BUFFER_DIM : w;
    ls->pending_req_h = h > (uint32_t)SWM_MAX_BUFFER_DIM ? (uint32_t)SWM_MAX_BUFFER_DIM : h;
    ls->pending_dirty = true;
}

static void ls_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t anchor) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    if (anchor > 15u) {
        wl_resource_post_error(r, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "invalid anchor");
        return;
    }
    ls->pending_anchor = anchor;
    ls->pending_dirty = true;
}

static void ls_set_exclusive_zone(struct wl_client *c, struct wl_resource *r, int32_t zone) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    ls->pending_exclusive_zone = zone > SWM_MAX_BUFFER_DIM ? SWM_MAX_BUFFER_DIM : zone;
    ls->pending_dirty = true;
}

static void ls_set_margin(struct wl_client *c, struct wl_resource *r,
                          int32_t top, int32_t right, int32_t bottom, int32_t left) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    ls->pending_margin_top = clamp_margin(top);
    ls->pending_margin_right = clamp_margin(right);
    ls->pending_margin_bottom = clamp_margin(bottom);
    ls->pending_margin_left = clamp_margin(left);
    ls->pending_dirty = true;
}

static void ls_set_kb_interactivity(struct wl_client *c, struct wl_resource *r, uint32_t mode) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    if (mode > ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND) {
        wl_resource_post_error(r, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "invalid keyboard interactivity %u", mode);
        return;
    }
    ls->pending_kb_interactivity = mode;
    ls->pending_dirty = true;
}

static void ls_get_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *popup) {
    (void)c;
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls || !popup) return;
    swm_popup_attach_layer(popup, ls);
}
static void ls_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial) {}
static void ls_destroy(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }

static void ls_set_layer(struct wl_client *c, struct wl_resource *r, uint32_t layer) {
    struct swm_layer_surface *ls = wl_resource_get_user_data(r);
    if (!ls) return;
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(r, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_LAYER, "invalid layer");
        return;
    }
    ls->pending_layer = layer;
    ls->pending_dirty = true;
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
    .set_size = ls_set_size,
    .set_anchor = ls_set_anchor,
    .set_exclusive_zone = ls_set_exclusive_zone,
    .set_margin = ls_set_margin,
    .set_keyboard_interactivity = ls_set_kb_interactivity,
    .get_popup = ls_get_popup,
    .ack_configure = ls_ack_configure,
    .destroy = ls_destroy,
    .set_layer = ls_set_layer,
};

/* ---------- zwlr_layer_shell_v1 ---------- */

static void shell_get_layer_surface(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface_res,
                                    struct wl_resource *output_res, uint32_t layer,
                                    const char *namespace) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);

    if (!surf || swm_surface_has_role(surf)) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                               "invalid layer %u", layer);
        return;
    }

    struct swm_layer_surface *ls = calloc(1, sizeof(*ls));
    if (!ls) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *ls_res = wl_resource_create(client, &zwlr_layer_surface_v1_interface,
                                                    wl_resource_get_version(res), id);
    if (!ls_res) {
        free(ls);
        wl_client_post_no_memory(client);
        return;
    }

    ls->server = s;
    ls->surface = surf;
    ls->resource = ls_res;
    ls->layer = layer;
    ls->pending_layer = layer;
    ls->namespace = namespace ? strdup(namespace) : NULL;
    if (output_res && !swm_output_resource_is_primary(output_res)) {
        const char *oname = swm_output_resource_name(output_res);
        if (oname && oname[0] != '\0') {
            snprintf(ls->output_name, sizeof(ls->output_name), "%s", oname);
        }
    }
    surf->layer_surface = ls;
    wl_list_insert(s->layer_surfaces.prev, &ls->link);

    wl_resource_set_implementation(ls_res, &layer_surface_impl, ls, ls_resource_destroy);
}

static void shell_destroy(struct wl_client *c, struct wl_resource *r) {
    wl_resource_destroy(r);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
    .get_layer_surface = shell_get_layer_surface,
    .destroy = shell_destroy,
};

static void bind_layer_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t v = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &zwlr_layer_shell_v1_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &layer_shell_impl, data, NULL);
}

bool swm_layer_shell_init(struct swm_server *s) {
    wl_list_init(&s->layer_surfaces);
    s->layer_shell_global = wl_global_create(s->display, &zwlr_layer_shell_v1_interface, 4,
                                             s, bind_layer_shell);
    return s->layer_shell_global != NULL;
}
