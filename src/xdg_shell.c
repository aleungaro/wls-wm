#include "server.h"
#include "xdg-shell-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SWM_MAX_POPUPS 64

struct swm_positioner {
    int32_t width;
    int32_t height;
    int32_t anchor_x;
    int32_t anchor_y;
    int32_t anchor_w;
    int32_t anchor_h;
    uint32_t anchor;
    uint32_t gravity;
    uint32_t constraint_adj;
    int32_t offset_x;
    int32_t offset_y;
    bool has_size;
    bool has_anchor_rect;
};

struct swm_xdg_surface {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *resource;
    struct wl_listener surface_destroy;
    struct swm_view *view;
    struct swm_popup *popup;
    int32_t geom_x, geom_y, geom_w, geom_h;
    bool has_geom;
};

/* ---------- xdg_positioner ---------- */

static void positioner_resource_destroy(struct wl_resource *res) {
    struct swm_positioner *pos = wl_resource_get_user_data(res);
    free(pos);
}

static void pos_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "positioner size must be positive");
        return;
    }
    pos->width = w;
    pos->height = h;
    pos->has_size = true;
}

static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r,
                                int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    if (w < 0 || h < 0) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "positioner anchor rect size must be non-negative");
        return;
    }
    pos->anchor_x = x;
    pos->anchor_y = y;
    pos->anchor_w = w;
    pos->anchor_h = h;
    pos->has_anchor_rect = true;
}

static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    if (a > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "invalid anchor value");
        return;
    }
    pos->anchor = a;
}

static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    if (g > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "invalid gravity value");
        return;
    }
    pos->gravity = g;
}

static void pos_set_constraint_adj(struct wl_client *c, struct wl_resource *r, uint32_t adj) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    pos->constraint_adj = adj;
}

static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
    (void)c;
    struct swm_positioner *pos = wl_resource_get_user_data(r);
    if (!pos) return;
    pos->offset_x = x;
    pos->offset_y = y;
}

static void pos_set_reactive(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}

static void pos_set_parent_size(struct wl_client *c, struct wl_resource *r,
                                int32_t pw, int32_t ph) {
    (void)c; (void)r; (void)pw; (void)ph;
}

static void pos_set_parent_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c; (void)r; (void)serial;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = pos_destroy,
    .set_size = pos_set_size,
    .set_anchor_rect = pos_set_anchor_rect,
    .set_anchor = pos_set_anchor,
    .set_gravity = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint_adj,
    .set_offset = pos_set_offset,
    .set_reactive = pos_set_reactive,
    .set_parent_size = pos_set_parent_size,
    .set_parent_configure = pos_set_parent_configure,
};

/* ---------- Popup Positioning & Lifecycle Helpers ---------- */

static bool popup_parent_screen_origin(const struct swm_popup *p, double *out_x, double *out_y) {
    if (p->parent_popup) {
        *out_x = p->parent_popup->screen_x;
        *out_y = p->parent_popup->screen_y;
        return true;
    }
    if (p->parent_layer) {
        *out_x = p->parent_layer->x;
        *out_y = p->parent_layer->y;
        return true;
    }
    if (p->parent_view) {
        const struct swm_view *v = p->parent_view;
        const struct swm_layout *l = &p->server->layout;
        if (v->fullscreen) {
            *out_x = 0.0;
            *out_y = 0.0;
        } else if (v->floating) {
            *out_x = v->x;
            *out_y = v->y;
        } else if (v->column && v->column->ws) {
            const struct swm_workspace *ws = v->column->ws;
            double ws_y = (double)ws->index * l->viewport_h - l->cam_y.pos;
            *out_x = v->x - ws->cam_x.pos;
            *out_y = v->y + ws_y;
        } else {
            *out_x = v->x;
            *out_y = v->y;
        }
        return true;
    }
    *out_x = 0.0;
    *out_y = 0.0;
    return false;
}

static uint32_t flip_anchor_x(uint32_t a) {
    switch (a) {
    case XDG_POSITIONER_ANCHOR_LEFT:         return XDG_POSITIONER_ANCHOR_RIGHT;
    case XDG_POSITIONER_ANCHOR_RIGHT:        return XDG_POSITIONER_ANCHOR_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:     return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:    return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:  return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    default: return a;
    }
}

static uint32_t flip_anchor_y(uint32_t a) {
    switch (a) {
    case XDG_POSITIONER_ANCHOR_TOP:          return XDG_POSITIONER_ANCHOR_BOTTOM;
    case XDG_POSITIONER_ANCHOR_BOTTOM:       return XDG_POSITIONER_ANCHOR_TOP;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:     return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:  return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:    return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    default: return a;
    }
}

static uint32_t flip_gravity_x(uint32_t g) {
    switch (g) {
    case XDG_POSITIONER_GRAVITY_LEFT:         return XDG_POSITIONER_GRAVITY_RIGHT;
    case XDG_POSITIONER_GRAVITY_RIGHT:        return XDG_POSITIONER_GRAVITY_LEFT;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:     return XDG_POSITIONER_GRAVITY_TOP_RIGHT;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:    return XDG_POSITIONER_GRAVITY_TOP_LEFT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:  return XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: return XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
    default: return g;
    }
}

static uint32_t flip_gravity_y(uint32_t g) {
    switch (g) {
    case XDG_POSITIONER_GRAVITY_TOP:          return XDG_POSITIONER_GRAVITY_BOTTOM;
    case XDG_POSITIONER_GRAVITY_BOTTOM:       return XDG_POSITIONER_GRAVITY_TOP;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:     return XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:  return XDG_POSITIONER_GRAVITY_TOP_LEFT;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:    return XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: return XDG_POSITIONER_GRAVITY_TOP_RIGHT;
    default: return g;
    }
}

static int32_t clamp_pos_coord(int64_t v) {
    if (v < -(int64_t)SWM_MAX_BUFFER_DIM) return -SWM_MAX_BUFFER_DIM;
    if (v > (int64_t)SWM_MAX_BUFFER_DIM)  return SWM_MAX_BUFFER_DIM;
    return (int32_t)v;
}

static void eval_positioner_xy(const struct swm_positioner *pos,
                               uint32_t anchor, uint32_t gravity,
                               int32_t w, int32_t h,
                               int32_t *out_rx, int32_t *out_ry) {
    int64_t ax, ay;
    switch (anchor) {
    case XDG_POSITIONER_ANCHOR_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        ax = (int64_t)pos->anchor_x;
        break;
    case XDG_POSITIONER_ANCHOR_RIGHT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        ax = (int64_t)pos->anchor_x + (int64_t)pos->anchor_w;
        break;
    default:
        ax = (int64_t)pos->anchor_x + (int64_t)pos->anchor_w / 2;
        break;
    }

    switch (anchor) {
    case XDG_POSITIONER_ANCHOR_TOP:
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        ay = (int64_t)pos->anchor_y;
        break;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        ay = (int64_t)pos->anchor_y + (int64_t)pos->anchor_h;
        break;
    default:
        ay = (int64_t)pos->anchor_y + (int64_t)pos->anchor_h / 2;
        break;
    }

    int64_t rx, ry;
    switch (gravity) {
    case XDG_POSITIONER_GRAVITY_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
        rx = ax - (int64_t)w;
        break;
    case XDG_POSITIONER_GRAVITY_RIGHT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
        rx = ax;
        break;
    default:
        rx = ax - (int64_t)w / 2;
        break;
    }

    switch (gravity) {
    case XDG_POSITIONER_GRAVITY_TOP:
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
        ry = ay - (int64_t)h;
        break;
    case XDG_POSITIONER_GRAVITY_BOTTOM:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
        ry = ay;
        break;
    default:
        ry = ay - (int64_t)h / 2;
        break;
    }

    *out_rx = clamp_pos_coord(rx + (int64_t)pos->offset_x);
    *out_ry = clamp_pos_coord(ry + (int64_t)pos->offset_y);
}

static void apply_positioner(struct swm_popup *p, const struct swm_positioner *pos) {
    int32_t w = pos->width > 0 ? pos->width : 200;
    int32_t h = pos->height > 0 ? pos->height : 120;
    if (w > SWM_MAX_BUFFER_DIM) w = SWM_MAX_BUFFER_DIM;
    if (h > SWM_MAX_BUFFER_DIM) h = SWM_MAX_BUFFER_DIM;

    int32_t rx = 0, ry = 0;
    eval_positioner_xy(pos, pos->anchor, pos->gravity, w, h, &rx, &ry);

    swm_popups_update_positions(p->server);
    double px = 0.0, py = 0.0;
    popup_parent_screen_origin(p, &px, &py);

    const struct swm_layout *l = &p->server->layout;
    double min_x = l->strut_left;
    double max_x = l->viewport_w - l->strut_right;
    double min_y = l->strut_top;
    double max_y = l->viewport_h - l->strut_bottom;
    if (max_x <= min_x + 32.0) { min_x = 0.0; max_x = l->viewport_w; }
    if (max_y <= min_y + 32.0) { min_y = 0.0; max_y = l->viewport_h; }

    double sx = px + (double)rx;
    double sy = py + (double)ry;

    /* 1. Flip if constrained and requested */
    if ((pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X) &&
        (sx < min_x || sx + (double)w > max_x)) {
        int32_t frx = 0, fry = 0;
        eval_positioner_xy(pos, flip_anchor_x(pos->anchor), flip_gravity_x(pos->gravity),
                           w, h, &frx, &fry);
        double fsx = px + (double)frx;
        if (fsx >= min_x && fsx + (double)w <= max_x) {
            rx = frx;
            sx = fsx;
        }
    }
    if ((pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y) &&
        (sy < min_y || sy + (double)h > max_y)) {
        int32_t frx = 0, fry = 0;
        eval_positioner_xy(pos, flip_anchor_y(pos->anchor), flip_gravity_y(pos->gravity),
                           w, h, &frx, &fry);
        double fsy = py + (double)fry;
        if (fsy >= min_y && fsy + (double)h <= max_y) {
            ry = fry;
            sy = fsy;
        }
    }

    /* 2. Slide within viewport bounds */
    if (pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X) {
        if (sx + (double)w > max_x) sx = max_x - (double)w;
        if (sx < min_x) sx = min_x;
        rx = clamp_pos_coord((int64_t)llround(sx - px));
    }
    if (pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y) {
        if (sy + (double)h > max_y) sy = max_y - (double)h;
        if (sy < min_y) sy = min_y;
        ry = clamp_pos_coord((int64_t)llround(sy - py));
    }

    /* 3. Resize if still overflowing and requested */
    if ((pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X) &&
        sx + (double)w > max_x) {
        int32_t avail = (int32_t)(max_x - sx);
        if (avail < 16) avail = 16;
        if (avail < w) w = avail;
    }
    if ((pos->constraint_adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y) &&
        sy + (double)h > max_y) {
        int32_t avail = (int32_t)(max_y - sy);
        if (avail < 16) avail = 16;
        if (avail < h) h = avail;
    }

    p->rel_x = rx;
    p->rel_y = ry;
    p->w = w;
    p->h = h;
    p->screen_x = px + (double)rx;
    p->screen_y = py + (double)ry;
}

static bool popup_descends_from_view(const struct swm_popup *p, const struct swm_view *view) {
    int guard = 0;
    for (const struct swm_popup *cur = p; cur && guard < SWM_MAX_POPUPS; cur = cur->parent_popup, guard++) {
        if (cur->parent_view == view) return true;
    }
    return false;
}

static bool popup_descends_from_popup(const struct swm_popup *p, const struct swm_popup *ancestor) {
    int guard = 0;
    for (const struct swm_popup *cur = p->parent_popup; cur && guard < SWM_MAX_POPUPS; cur = cur->parent_popup, guard++) {
        if (cur == ancestor) return true;
    }
    return false;
}

static void dismiss_child_popups_of_view(struct swm_server *s, struct swm_view *view) {
    struct swm_popup *p, *tmp;
    wl_list_for_each_reverse_safe(p, tmp, &s->popups, link) {
        if (popup_descends_from_view(p, view)) {
            if (p->parent_view == view) p->parent_view = NULL;
            p->mapped = false;
            if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
            if (p->xdg_popup) xdg_popup_send_popup_done(p->xdg_popup);
        }
    }
}

static void dismiss_child_popups_of_popup(struct swm_server *s, struct swm_popup *parent) {
    struct swm_popup *p, *tmp;
    wl_list_for_each_reverse_safe(p, tmp, &s->popups, link) {
        if (popup_descends_from_popup(p, parent)) {
            if (p->parent_popup == parent) p->parent_popup = NULL;
            p->mapped = false;
            if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
            if (p->xdg_popup) xdg_popup_send_popup_done(p->xdg_popup);
        }
    }
}

static bool popup_descends_from_layer(const struct swm_popup *p,
                                      const struct swm_layer_surface *ls) {
    int guard = 0;
    for (const struct swm_popup *cur = p; cur && guard < SWM_MAX_POPUPS; cur = cur->parent_popup, guard++) {
        if (cur->parent_layer == ls) return true;
    }
    return false;
}

void swm_popups_dismiss_for_layer(struct swm_server *s, struct swm_layer_surface *ls) {
    if (!s || !ls) return;
    struct swm_popup *p, *tmp;
    wl_list_for_each_reverse_safe(p, tmp, &s->popups, link) {
        if (popup_descends_from_layer(p, ls)) {
            if (p->parent_layer == ls) p->parent_layer = NULL;
            p->mapped = false;
            if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
            if (p->xdg_popup) xdg_popup_send_popup_done(p->xdg_popup);
        }
    }
}

static const struct xdg_popup_interface popup_impl;

bool swm_popup_attach_layer(struct wl_resource *popup_res, struct swm_layer_surface *ls) {
    if (!popup_res || !ls || !ls->server) return false;
    if (!wl_resource_instance_of(popup_res, &xdg_popup_interface, &popup_impl)) return false;
    struct swm_popup *p = wl_resource_get_user_data(popup_res);
    if (!p || p->parent_view || p->parent_popup || p->parent_layer) return false;
    if (wl_resource_get_client(popup_res) != wl_resource_get_client(ls->resource)) return false;
    p->parent_layer = ls;
    swm_popups_update_positions(ls->server);
    return true;
}

void swm_popups_update_positions(struct swm_server *s) {
    if (!s) return;
    struct swm_popup *p;
    wl_list_for_each(p, &s->popups, link) {
        double px = 0.0, py = 0.0;
        popup_parent_screen_origin(p, &px, &py);
        p->screen_x = px + (double)p->rel_x;
        p->screen_y = py + (double)p->rel_y;
    }
}

void swm_popups_dismiss_all(struct swm_server *s) {
    if (!s) return;
    bool changed = false;
    struct swm_popup *p, *tmp;
    wl_list_for_each_reverse_safe(p, tmp, &s->popups, link) {
        if (p->mapped) changed = true;
        p->mapped = false;
        if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
        if (p->xdg_popup) {
            xdg_popup_send_popup_done(p->xdg_popup);
        }
    }
    if (changed) {
        swm_schedule_redraw(s);
    }
}

struct swm_popup *swm_popup_at(struct swm_server *s, double x, double y,
                               double *out_sx, double *out_sy) {
    if (!s || wl_list_empty(&s->popups)) return NULL;
    swm_popups_update_positions(s);
    struct swm_popup *p;
    wl_list_for_each_reverse(p, &s->popups, link) {
        if (!p->mapped || !p->surface) continue;
        double pw = (double)(p->w > 0 ? p->w : p->surface->width);
        double ph = (double)(p->h > 0 ? p->h : p->surface->height);
        if (pw <= 0.0 || ph <= 0.0) continue;
        if (x >= p->screen_x && x <= p->screen_x + pw &&
            y >= p->screen_y && y <= p->screen_y + ph) {
            double gx = p->has_geom ? (double)p->geom_x : 0.0;
            double gy = p->has_geom ? (double)p->geom_y : 0.0;
            if (out_sx) *out_sx = (x - p->screen_x) + gx;
            if (out_sy) *out_sy = (y - p->screen_y) + gy;
            return p;
        }
    }
    return NULL;
}

void swm_popup_commit(struct swm_popup *p) {
    if (!p || !p->server || !p->surface) return;
    struct swm_server *s = p->server;

    if (!p->configured) {
        /* If created with NULL parent and never attached via zwlr_layer_surface_v1.get_popup,
         * fall back only to the same client's focused view (Security S3). */
        if (!p->parent_view && !p->parent_popup && !p->parent_layer) {
            struct swm_view *foc = swm_layout_focused_view(&s->layout);
            struct wl_client *pc = p->xdg_popup ? wl_resource_get_client(p->xdg_popup) : NULL;
            if (foc && foc->surface && foc->surface->resource &&
                pc && wl_resource_get_client(foc->surface->resource) == pc) {
                p->parent_view = foc;
            } else {
                if (p->xdg_popup) xdg_popup_send_popup_done(p->xdg_popup);
                return;
            }
        }
        swm_popups_update_positions(s);
        p->configured = true;
        if (p->xdg_popup && p->xdg_surface) {
            xdg_popup_send_configure(p->xdg_popup, p->rel_x, p->rel_y, p->w, p->h);
            uint32_t serial = wl_display_next_serial(s->display);
            xdg_surface_send_configure(p->xdg_surface, serial);
        }
        return;
    }

    if (p->surface->has_buffer) {
        if (!p->mapped) {
            p->mapped = true;
            swm_popups_update_positions(s);
        }
        swm_schedule_redraw(s);
    } else if (p->mapped) {
        p->mapped = false;
        if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
        swm_schedule_redraw(s);
    }
}

/* ---------- xdg_popup ---------- */

static void destroy_popup_state(struct swm_popup *p) {
    if (!p) return;
    struct swm_server *s = p->server;
    if (s) {
        dismiss_child_popups_of_popup(s, p);
        if (s->popup_ptr_focus == p) s->popup_ptr_focus = NULL;
    }
    if (p->xdg_popup) {
        wl_resource_set_user_data(p->xdg_popup, NULL);
        p->xdg_popup = NULL;
    }
    if (p->surface && p->surface->popup == p) {
        p->surface->popup = NULL;
    }
    wl_list_remove(&p->link);
    free(p);
    if (s) swm_schedule_redraw(s);
}

static void popup_resource_destroy(struct wl_resource *res) {
    struct swm_popup *p = wl_resource_get_user_data(res);
    if (!p) return;
    p->xdg_popup = NULL;
    if (p->xdg_surface) {
        struct swm_xdg_surface *xs = wl_resource_get_user_data(p->xdg_surface);
        if (xs && xs->popup == p) {
            xs->popup = NULL;
        }
    }
    destroy_popup_state(p);
}

static void popup_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void popup_grab(struct wl_client *c, struct wl_resource *r,
                       struct wl_resource *seat, uint32_t serial) {
    (void)c; (void)seat; (void)serial;
    struct swm_popup *p = wl_resource_get_user_data(r);
    if (!p) return;
    if (p->mapped) {
        wl_resource_post_error(r, XDG_POPUP_ERROR_INVALID_GRAB,
                               "cannot grab an already-mapped popup");
        return;
    }
    p->grabbed = true;
}

static void popup_reposition(struct wl_client *c, struct wl_resource *r,
                             struct wl_resource *pos_res, uint32_t token) {
    (void)c;
    struct swm_popup *p = wl_resource_get_user_data(r);
    struct swm_positioner *pos = pos_res ? wl_resource_get_user_data(pos_res) : NULL;
    if (!p || !pos || !p->xdg_surface) return;

    apply_positioner(p, pos);
    if (wl_resource_get_version(r) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION) {
        xdg_popup_send_repositioned(r, token);
    }
    xdg_popup_send_configure(r, p->rel_x, p->rel_y, p->w, p->h);
    uint32_t serial = wl_display_next_serial(p->server->display);
    xdg_surface_send_configure(p->xdg_surface, serial);
    swm_schedule_redraw(p->server);
}

static const struct xdg_popup_interface popup_impl = {
    .destroy = popup_destroy,
    .grab = popup_grab,
    .reposition = popup_reposition,
};

/* ---------- xdg_toplevel ---------- */

void swm_view_configure(struct swm_view *view) {
    if (!view || !view->xdg_toplevel || !view->xdg_surface) {
        return;
    }

    int32_t w = view->w > 0.0 ? (int32_t)view->w : 640;
    int32_t h = view->h > 0.0 ? (int32_t)view->h : 480;
    struct swm_server *s = view->server;
    bool active = (s->keyboard_focus == view);
    bool is_fs = view->fullscreen;
    bool is_max = !is_fs && (view->floating
        ? view->float_maximized
        : (view->column && view->column->maximized));
    bool is_float = view->floating;
    bool is_suspended = false;
    if (s->session_lock_active) {
        is_suspended = true;
    } else if (!view->sticky) {
        if (view->floating) {
            is_suspended = (view->float_ws && view->float_ws != s->layout.active_ws);
        } else if (view->column) {
            is_suspended = (view->column->ws != s->layout.active_ws);
        }
    }

    /* Skip no-op configure broadcasts when geometry & states haven't changed */
    if (view->has_sent_cfg && view->last_cfg_w == w &&
        view->last_cfg_h == h && view->last_cfg_active == active &&
        view->last_cfg_fullscreen == is_fs && view->last_cfg_maximized == is_max &&
        view->last_cfg_floating == is_float && view->last_cfg_suspended == is_suspended) {
        return;
    }
    bool first_cfg = !view->has_sent_cfg;
    view->has_sent_cfg = true;
    view->last_cfg_w = w;
    view->last_cfg_h = h;
    view->last_cfg_active = active;
    view->last_cfg_fullscreen = is_fs;
    view->last_cfg_maximized = is_max;
    view->last_cfg_floating = is_float;
    view->last_cfg_suspended = is_suspended;

    uint32_t top_ver = wl_resource_get_version(view->xdg_toplevel);
    if (first_cfg && top_ver >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
        int32_t bw = (int32_t)(s->layout.viewport_w - s->layout.strut_left - s->layout.strut_right);
        int32_t bh = (int32_t)(s->layout.viewport_h - s->layout.strut_top - s->layout.strut_bottom);
        if (bw > 0 && bh > 0) {
            xdg_toplevel_send_configure_bounds(view->xdg_toplevel, bw, bh);
        }
    }
    if (first_cfg && top_ver >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
        struct wl_array caps;
        wl_array_init(&caps);
        uint32_t *c = wl_array_add(&caps, sizeof(uint32_t));
        if (c) *c = XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;
        c = wl_array_add(&caps, sizeof(uint32_t));
        if (c) *c = XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN;
        xdg_toplevel_send_wm_capabilities(view->xdg_toplevel, &caps);
        wl_array_release(&caps);
    }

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
    if (is_suspended && top_ver >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION) {
        st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_SUSPENDED;
    }
    if (!is_float && !is_fs && top_ver >= 2) {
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

static void detach_view_from_server(struct swm_view *view) {
    if (!view || !view->server) return;
    struct swm_server *s = view->server;
    dismiss_child_popups_of_view(s, view);
    /* Clear parent_view back-pointers across all mapped and unmapped views to prevent UAF */
    view->parent_view = NULL;
    swm_layout_clear_parent_view(&s->layout, view);
    struct swm_surface *surf;
    wl_list_for_each(surf, &s->surfaces, link) {
        if (surf->view && surf->view->parent_view == view) {
            surf->view->parent_view = NULL;
        }
    }
    if (s->pointer_focus == view) s->pointer_focus = NULL;
    if (s->keyboard_focus == view) s->keyboard_focus = NULL;
    if (s->prev_keyboard_focus == view) s->prev_keyboard_focus = NULL;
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
        } else if (!next_foc && !s->layer_kb_focus) {
            swm_text_input_set_focus(s, NULL);
        }
    }
}

static void toplevel_resource_destroy(struct wl_resource *res) {
    struct swm_view *view = wl_resource_get_user_data(res);
    if (!view) return;

    struct swm_server *s = view->server;
    detach_view_from_server(view);
    view->xdg_toplevel = NULL;
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
}

static void toplevel_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void toplevel_set_parent(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *parent) {
    (void)c;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view) return;
    if (!parent) {
        view->parent_view = NULL;
        return;
    }
    struct swm_view *pv = wl_resource_get_user_data(parent);
    if (!pv || pv == view) {
        view->parent_view = NULL;
        return;
    }
    /* Reject parent cycles (fail closed at depth 64) */
    int guard = 0;
    struct swm_view *cur = pv;
    for (; cur && guard < 64; cur = cur->parent_view, guard++) {
        if (cur == view) return;
    }
    if (cur != NULL) return;
    view->parent_view = pv;
}
static void toplevel_set_title(struct wl_client *c, struct wl_resource *r, const char *title) {
    (void)c;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view) return;
    free(view->title);
    view->title = title ? strndup(title, 512) : NULL;
    if (view->server) swm_ipc_mark_dirty(view->server);
}
static void toplevel_set_app_id(struct wl_client *c, struct wl_resource *r, const char *app_id) {
    (void)c;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view) return;
    free(view->app_id);
    view->app_id = app_id ? strndup(app_id, 512) : NULL;
    if (view->server) swm_ipc_mark_dirty(view->server);
}
static void toplevel_show_window_menu(struct wl_client *c, struct wl_resource *r,
                                      struct wl_resource *seat, uint32_t serial,
                                      int32_t x, int32_t y) {
    (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y;
}
static void toplevel_move(struct wl_client *c, struct wl_resource *r,
                          struct wl_resource *seat, uint32_t serial) {
    (void)seat;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view || !view->server) return;
    struct swm_server *s = view->server;
    if (s->session_lock_active || s->layout.overview_active ||
        !view->mapped || view->fullscreen ||
        s->pressed_buttons == 0 || serial != s->last_ptr_button_serial ||
        s->pointer_focus != view ||
        !swm_seat_client_has_pointer_focus(s, c)) {
        return;
    }
    swm_layout_focus_view(&s->layout, view);
    swm_seat_set_keyboard_focus(s, view);
    if (!view->floating) {
        swm_layout_toggle_floating(&s->layout);
        swm_configure_all_views(s);
        swm_ipc_mark_dirty(s);
    }
    if (view->floating) {
        if (s->pointer_x < view->x || s->pointer_x > view->x + view->w ||
            s->pointer_y < view->y || s->pointer_y > view->y + view->h) {
            view->x = swm_snap_px(s->pointer_x - view->w * 0.5, s->layout.scale);
            view->y = swm_snap_px(s->pointer_y - 16.0, s->layout.scale);
        }
        s->drag_view = view;
        s->drag_mode = SWM_DRAG_MOVE;
        s->drag_off_x = s->pointer_x - view->x;
        s->drag_off_y = s->pointer_y - view->y;
        swm_schedule_redraw(s);
    }
}
static void toplevel_resize(struct wl_client *c, struct wl_resource *r,
                            struct wl_resource *seat, uint32_t serial, uint32_t edges) {
    (void)seat;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view || !view->server) return;
    struct swm_server *s = view->server;
    if (s->session_lock_active || s->layout.overview_active ||
        !view->mapped || view->fullscreen ||
        s->pressed_buttons == 0 || serial != s->last_ptr_button_serial ||
        s->pointer_focus != view ||
        !swm_seat_client_has_pointer_focus(s, c)) {
        return;
    }
    swm_layout_focus_view(&s->layout, view);
    swm_seat_set_keyboard_focus(s, view);
    s->drag_view = view;
    s->drag_mode = SWM_DRAG_RESIZE;
    s->drag_edges = edges;
    s->drag_start_x = s->pointer_x;
    s->drag_start_y = s->pointer_y;
    s->drag_start_view_x = view->x;
    s->drag_start_view_y = view->y;
    s->drag_start_w = view->w;
    s->drag_start_h = view->h;
}
static void toplevel_set_max_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view || w < 0 || h < 0) return;
    view->max_w = w > SWM_MAX_BUFFER_DIM ? SWM_MAX_BUFFER_DIM : w;
    view->max_h = h > SWM_MAX_BUFFER_DIM ? SWM_MAX_BUFFER_DIM : h;
}
static void toplevel_set_min_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    struct swm_view *view = wl_resource_get_user_data(r);
    if (!view || w < 0 || h < 0) return;
    view->min_w = w > SWM_MAX_BUFFER_DIM ? SWM_MAX_BUFFER_DIM : w;
    view->min_h = h > SWM_MAX_BUFFER_DIM ? SWM_MAX_BUFFER_DIM : h;
}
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
    /* Only allow the currently focused, mapped view to enter fullscreen (WS8) */
    if (!view->mapped || view != view->server->keyboard_focus) {
        return;
    }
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
static void toplevel_set_minimized(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}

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

static void on_xdg_surface_wl_destroy(struct wl_listener *listener, void *data) {
    struct swm_xdg_surface *xs = wl_container_of(listener, xs, surface_destroy);
    (void)data;
    wl_list_remove(&xs->surface_destroy.link);
    wl_list_init(&xs->surface_destroy.link);
    xs->surface = NULL;
}

static void xdg_surface_resource_destroy(struct wl_resource *res) {
    struct swm_xdg_surface *xs = wl_resource_get_user_data(res);
    if (!xs) return;

    wl_list_remove(&xs->surface_destroy.link);
    if (xs->surface) {
        xs->surface->xdg_surface_bound = false;
    }

    if (xs->view) {
        struct swm_view *view = xs->view;
        detach_view_from_server(view);
        if (view->xdg_toplevel) {
            wl_resource_set_user_data(view->xdg_toplevel, NULL);
            view->xdg_toplevel = NULL;
        }
        if (view->xdg_decoration) {
            wl_resource_set_user_data(view->xdg_decoration, NULL);
            view->xdg_decoration = NULL;
        }
        if (view->surface && view->surface->view == view) {
            view->surface->view = NULL;
        }
        free(view->title);
        free(view->app_id);
        free(view);
    }

    if (xs->popup) {
        xs->popup->xdg_surface = NULL;
        destroy_popup_state(xs->popup);
    }

    free(xs);
}

static void xdg_surface_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res,
                                     uint32_t id) {
    struct swm_xdg_surface *xs = wl_resource_get_user_data(res);
    if (!xs || !xs->surface || xs->view || xs->popup) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_surface already has a role");
        return;
    }
    struct swm_view *view = calloc(1, sizeof(*view));
    if (!view) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *top = wl_resource_create(client, &xdg_toplevel_interface,
                                                 wl_resource_get_version(res), id);
    if (!top) {
        free(view);
        wl_client_post_no_memory(client);
        return;
    }

    if (xs->server->next_view_id == 0) {
        xs->server->next_view_id = 1;
    }
    view->id = xs->server->next_view_id++;
    view->server = xs->server;
    view->surface = xs->surface;
    view->xdg_surface = res;
    view->xdg_toplevel = top;
    view->geom_x = xs->geom_x;
    view->geom_y = xs->geom_y;
    view->geom_w = xs->geom_w;
    view->geom_h = xs->geom_h;
    view->has_geom = xs->has_geom;
    wl_list_init(&view->link);

    xs->view = view;
    xs->surface->view = view;
    wl_resource_set_implementation(top, &toplevel_impl, view, toplevel_resource_destroy);
}

static void xdg_surface_get_popup(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *parent_res,
                                  struct wl_resource *pos_res) {
    struct swm_xdg_surface *xs = wl_resource_get_user_data(res);
    if (!xs || !xs->surface || xs->view || xs->popup) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_surface already has a role");
        return;
    }
    struct swm_positioner *pos = pos_res ? wl_resource_get_user_data(pos_res) : NULL;
    if (!pos || !pos->has_size || !pos->has_anchor_rect) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                               "incomplete xdg_positioner");
        return;
    }

    struct swm_view *parent_view = NULL;
    struct swm_popup *parent_popup = NULL;
    if (parent_res) {
        struct swm_xdg_surface *pxs = wl_resource_get_user_data(parent_res);
        if (!pxs || (!pxs->view && !pxs->popup)) {
            wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                                   "invalid popup parent");
            return;
        }
        parent_view = pxs->view;
        parent_popup = pxs->popup;
    }
    /* When parent_res == NULL, the client may attach this popup to a zwlr_layer_surface_v1
     * via get_popup() before initial commit; otherwise swm_popup_commit() validates fallback. */

    int popup_count = 0;
    struct swm_popup *iter;
    wl_list_for_each(iter, &xs->server->popups, link) {
        popup_count++;
    }
    if (popup_count >= SWM_MAX_POPUPS) {
        wl_client_post_no_memory(client);
        return;
    }

    struct swm_popup *p = calloc(1, sizeof(*p));
    if (!p) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *pop = wl_resource_create(client, &xdg_popup_interface,
                                                 wl_resource_get_version(res), id);
    if (!pop) {
        free(p);
        wl_client_post_no_memory(client);
        return;
    }

    p->server = xs->server;
    p->surface = xs->surface;
    p->xdg_surface = res;
    p->xdg_popup = pop;
    p->parent_view = parent_view;
    p->parent_popup = parent_popup;
    p->geom_x = xs->geom_x;
    p->geom_y = xs->geom_y;
    p->geom_w = xs->geom_w;
    p->geom_h = xs->geom_h;
    p->has_geom = xs->has_geom;

    /* Append at tail so list stays back-to-front (parents precede children) */
    wl_list_insert(xs->server->popups.prev, &p->link);
    apply_positioner(p, pos);

    xs->popup = p;
    xs->surface->popup = p;
    wl_resource_set_implementation(pop, &popup_impl, p, popup_resource_destroy);
}

static void xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *res,
                                            int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    struct swm_xdg_surface *xs = wl_resource_get_user_data(res);
    if (!xs || w <= 0 || h <= 0) return;

    xs->geom_x = x;
    xs->geom_y = y;
    xs->geom_w = w;
    xs->geom_h = h;
    xs->has_geom = true;

    if (xs->view) {
        xs->view->pending_geom_x = x;
        xs->view->pending_geom_y = y;
        xs->view->pending_geom_w = w;
        xs->view->pending_geom_h = h;
        xs->view->pending_has_geom = true;
        xs->view->pending_geom_dirty = true;
    }
    if (xs->popup) {
        xs->popup->pending_geom_x = x;
        xs->popup->pending_geom_y = y;
        xs->popup->pending_geom_w = w;
        xs->popup->pending_geom_h = h;
        xs->popup->pending_has_geom = true;
        xs->popup->pending_geom_dirty = true;
    }
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *res,
                                      uint32_t serial) {
    (void)client; (void)res; (void)serial;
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
    (void)c;
    wl_resource_destroy(r);
}

static void wm_base_create_positioner(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id) {
    struct swm_positioner *pos = calloc(1, sizeof(*pos));
    if (!pos) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *p = wl_resource_create(client, &xdg_positioner_interface,
                                               wl_resource_get_version(res), id);
    if (!p) {
        free(pos);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(p, &positioner_impl, pos, positioner_resource_destroy);
}

static void wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface_res) {
    struct swm_server *s = wl_resource_get_user_data(res);
    struct swm_surface *surf = wl_resource_get_user_data(surface_res);
    if (!surf || swm_surface_has_role(surf)) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE,
                               "wl_surface already has a role");
        return;
    }

    struct swm_xdg_surface *xs = calloc(1, sizeof(*xs));
    if (!xs) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *xres = wl_resource_create(client, &xdg_surface_interface,
                                                  wl_resource_get_version(res), id);
    if (!xres) {
        free(xs);
        wl_client_post_no_memory(client);
        return;
    }
    xs->server = s;
    xs->surface = surf;
    xs->resource = xres;
    xs->surface_destroy.notify = on_xdg_surface_wl_destroy;
    wl_resource_add_destroy_listener(surface_res, &xs->surface_destroy);
    surf->xdg_surface_bound = true;

    wl_resource_set_implementation(xres, &xdg_surface_impl, xs, xdg_surface_resource_destroy);
}

static void wm_base_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c; (void)r; (void)serial;
}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t v = version < 6 ? version : 6;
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
    (void)c;
    wl_resource_destroy(r);
}
static void deco_set_mode(struct wl_client *c, struct wl_resource *r, uint32_t mode) {
    (void)c; (void)mode;
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static void deco_unset_mode(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_toplevel_decoration_v1_interface toplevel_deco_impl = {
    .destroy = deco_destroy,
    .set_mode = deco_set_mode,
    .unset_mode = deco_unset_mode,
};

static void deco_mgr_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void deco_mgr_get_toplevel_decoration(struct wl_client *client, struct wl_resource *res,
                                             uint32_t id, struct wl_resource *toplevel_res) {
    struct swm_view *view = wl_resource_get_user_data(toplevel_res);
    if (view && view->xdg_decoration) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_toplevel already has a decoration object");
        return;
    }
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
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &deco_mgr_impl, data, NULL);
}

bool swm_xdg_shell_init(struct swm_server *s) {
    wl_list_init(&s->popups);
    s->xdg_wm_base_global = wl_global_create(s->display, &xdg_wm_base_interface, 6,
                                             s, bind_wm_base);
    s->xdg_decoration_global = wl_global_create(s->display,
                                                &zxdg_decoration_manager_v1_interface, 1,
                                                s, bind_decoration_mgr);
    return s->xdg_wm_base_global && s->xdg_decoration_global;
}
