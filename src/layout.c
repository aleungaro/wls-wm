#include "server.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SWM_OVERVIEW_ZOOM 0.48

double swm_snap_px(double logical, double scale) {
    if (scale <= 0.0) {
        scale = 1.0;
    }
    return round(logical * scale) / scale;
}

static struct swm_workspace *create_workspace(struct swm_layout *l) {
    struct swm_workspace *ws = calloc(1, sizeof(*ws));
    if (!ws) return NULL;
    wl_list_init(&ws->columns);
    ws->column_count = 0;
    ws->focused = NULL;
    swm_spring_init(&ws->cam_x, 0.0, 800.0, 1.0, 0.05);
    wl_list_insert(l->workspaces.prev, &ws->link);
    l->workspace_count++;
    return ws;
}

static bool workspace_has_views(const struct swm_layout *l, const struct swm_workspace *ws) {
    if (ws->column_count > 0) return true;
    struct swm_view *v;
    wl_list_for_each(v, &l->floating_views, link) {
        if (!v->sticky && v->float_ws == ws) return true;
    }
    return false;
}

static void reindex_workspaces(struct swm_layout *l) {
    int idx = 0;
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        ws->index = idx++;
    }
    if (l->active_ws) {
        double ty = swm_snap_px((double)l->active_ws->index * l->viewport_h, l->scale);
        swm_spring_set_target(&l->cam_y, ty);
    }
}

struct swm_view *swm_layout_fullscreen_view_for_ws(const struct swm_layout *l,
                                                   const struct swm_workspace *ws) {
    if (!l) return NULL;
    struct swm_view *fv;
    wl_list_for_each(fv, &l->floating_views, link) {
        if (fv->fullscreen && (fv->sticky || fv->float_ws == ws)) {
            return fv;
        }
    }
    if (ws) {
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (v->fullscreen) {
                    return v;
                }
            }
        }
    }
    return NULL;
}

static void update_fullscreen_cache(struct swm_layout *l) {
    if (!l) return;
    l->cached_fullscreen_view = swm_layout_fullscreen_view_for_ws(l, l->active_ws);
}

static void maintain_dynamic_workspaces(struct swm_layout *l) {
    struct swm_workspace *ws, *tmp;
    wl_list_for_each_safe(ws, tmp, &l->workspaces, link) {
        bool is_last = (ws->link.next == &l->workspaces);
        if (!workspace_has_views(l, ws) && ws != l->active_ws && !is_last) {
            wl_list_remove(&ws->link);
            free(ws);
            l->workspace_count--;
        }
    }

    if (wl_list_empty(&l->workspaces)) {
        l->active_ws = create_workspace(l);
    } else {
        /* Prune redundant trailing empty workspace when the preceding workspace is also empty */
        while (l->workspace_count > 1) {
            struct swm_workspace *last = wl_container_of(l->workspaces.prev, last, link);
            struct swm_workspace *prev = wl_container_of(last->link.prev, prev, link);
            if (!workspace_has_views(l, last) && !workspace_has_views(l, prev) &&
                last != l->active_ws) {
                wl_list_remove(&last->link);
                free(last);
                l->workspace_count--;
            } else {
                break;
            }
        }
        struct swm_workspace *last = wl_container_of(l->workspaces.prev, last, link);
        if (workspace_has_views(l, last)) {
            create_workspace(l);
        }
    }

    reindex_workspaces(l);
    update_fullscreen_cache(l);
}

void swm_layout_init(struct swm_layout *l, double vw, double vh, double scale) {
    memset(l, 0, sizeof(*l));
    wl_list_init(&l->workspaces);
    wl_list_init(&l->floating_views);
    l->workspace_count = 0;
    l->active_ws = NULL;
    l->focused_floating = NULL;
    l->cached_fullscreen_view = NULL;

    l->strut_top = 0.0;
    l->strut_bottom = 0.0;
    l->strut_left = 0.0;
    l->strut_right = 0.0;

    l->center_mode = SWM_CENTER_ON_OVERFLOW;
    l->width_preset_count = 4;
    l->width_presets[0] = (struct swm_width_preset){ 0.3333333333, false };
    l->width_presets[1] = (struct swm_width_preset){ 0.5,          false };
    l->width_presets[2] = (struct swm_width_preset){ 0.6666666667, false };
    l->width_presets[3] = (struct swm_width_preset){ 1.0,          false };

    l->viewport_w = vw > 0.0 ? vw : 1280.0;
    l->viewport_h = vh > 0.0 ? vh : 720.0;
    l->scale = scale > 0.0 ? scale : 1.0;
    l->gap = 12.0;
    l->outer_margin = 12.0;
    l->focus_ring_w = 3.0;
    l->corner_radius = 10.0;

    l->overview_active = false;
    l->minimap_alpha = 0.0;
    l->last_scroll_ns = 0;

    swm_spring_init(&l->cam_y, 0.0, 900.0, 1.0, 0.05);
    swm_spring_init(&l->overview_zoom, 1.0, 700.0, 1.0, 0.001);

    l->active_ws = create_workspace(l);
    reindex_workspaces(l);
    swm_spring_snap(&l->cam_y, 0.0);
}

void swm_layout_finish(struct swm_layout *l) {
    struct swm_view *fv, *fv_tmp;
    wl_list_for_each_safe(fv, fv_tmp, &l->floating_views, link) {
        wl_list_remove(&fv->link);
        wl_list_init(&fv->link);
        fv->floating = false;
        fv->sticky = false;
        fv->float_ws = NULL;
    }
    l->focused_floating = NULL;

    struct swm_workspace *ws, *ws_tmp;
    wl_list_for_each_safe(ws, ws_tmp, &l->workspaces, link) {
        struct swm_column *col, *col_tmp;
        wl_list_for_each_safe(col, col_tmp, &ws->columns, link) {
            struct swm_view *v, *v_tmp;
            wl_list_for_each_safe(v, v_tmp, &col->views, link) {
                wl_list_remove(&v->link);
                wl_list_init(&v->link);
                v->column = NULL;
            }
            wl_list_remove(&col->link);
            free(col);
        }
        wl_list_remove(&ws->link);
        free(ws);
    }
    l->workspace_count = 0;
    l->active_ws = NULL;
    l->cached_fullscreen_view = NULL;
    l->scratchpad_view = NULL;
    l->scratchpad_count = 0;
    l->scratchpad_idx = 0;
    memset(l->scratchpad_views, 0, sizeof(l->scratchpad_views));
}

void swm_layout_apply_config(struct swm_layout *l, const struct swm_config *cfg) {
    if (!l || !cfg) return;
    l->center_mode = cfg->center_mode;
    l->gap = cfg->gap;
    l->corner_radius = cfg->corner_radius;
    if (cfg->output_scale >= 0.5 && cfg->output_scale <= 4.0 &&
        fabs(cfg->output_scale - l->scale) > 1e-4) {
        double phys_w = l->viewport_w * l->scale;
        double phys_h = l->viewport_h * l->scale;
        l->scale = cfg->output_scale;
        l->viewport_w = phys_w / l->scale;
        l->viewport_h = phys_h / l->scale;
    }
    if (cfg->width_preset_count > 0) {
        l->width_preset_count = cfg->width_preset_count;
        for (int i = 0; i < cfg->width_preset_count; i++) {
            l->width_presets[i] = cfg->width_presets[i];
        }
    }
    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

struct swm_view *swm_layout_focused_view(const struct swm_layout *l) {
    if (!l) return NULL;
    if (l->focused_floating && swm_layout_is_view_visible(l, l->focused_floating)) {
        return l->focused_floating;
    }
    return l->active_ws ? l->active_ws->focused : NULL;
}

void swm_layout_resize_viewport(struct swm_layout *l, double vw, double vh, double scale) {
    if (vw <= 0.0 || vh <= 0.0) {
        return;
    }
    l->viewport_w = vw;
    l->viewport_h = vh;
    if (scale > 0.0) {
        l->scale = scale;
    }
    swm_layout_recompute(l);
    if (l->active_ws) {
        swm_spring_snap(&l->cam_y, swm_snap_px((double)l->active_ws->index * l->viewport_h, l->scale));
    }
    swm_layout_ensure_focused_visible(l);
}

static void recompute_workspace(struct swm_layout *l, struct swm_workspace *ws) {
    double s = l->scale;
    double gap = swm_snap_px(l->gap, s);
    double margin = swm_snap_px(l->outer_margin, s);
    double area_x = swm_snap_px(l->strut_left + margin, s);
    double area_y = swm_snap_px(l->strut_top + margin, s);
    double usable_w = swm_snap_px(l->viewport_w - l->strut_left - l->strut_right - 2.0 * margin, s);
    double usable_h = swm_snap_px(l->viewport_h - l->strut_top - l->strut_bottom - 2.0 * margin, s);
    if (usable_w < 100.0) usable_w = 100.0;
    if (usable_h < 100.0) usable_h = 100.0;

    double cursor_x = area_x;
    struct swm_column *col;
    wl_list_for_each(col, &ws->columns, link) {
        double raw_w = col->width_spec.is_px
            ? col->width_spec.value
            : usable_w * col->width_spec.value;
        if (raw_w > usable_w) raw_w = usable_w;
        if (raw_w < 160.0) raw_w = 160.0;
        double col_w = swm_snap_px(raw_w, s);

        col->x = swm_snap_px(cursor_x, s);
        col->w = col_w;

        int n = col->view_count > 0 ? col->view_count : 1;
        double total_vgap = gap * (double)(n - 1);
        double each_h = swm_snap_px((usable_h - total_vgap) / (double)n, s);
        double cursor_y = area_y;

        int idx = 0;
        struct swm_view *v;
        wl_list_for_each(v, &col->views, link) {
            double vh_i = (idx == n - 1)
                ? swm_snap_px(area_y + usable_h - cursor_y, s)
                : each_h;
            if (vh_i < 64.0) vh_i = 64.0;
            if (v->fullscreen) {
                v->x = 0.0;
                v->y = 0.0;
                v->w = l->viewport_w;
                v->h = l->viewport_h;
            } else {
                v->x = col->x;
                v->y = swm_snap_px(cursor_y, s);
                v->w = col->w;
                v->h = vh_i;
            }
            cursor_y += vh_i + gap;
            idx++;
        }

        cursor_x = col->x + col->w + gap;
    }
}

void swm_layout_recompute(struct swm_layout *l) {
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        recompute_workspace(l, ws);
    }
    update_fullscreen_cache(l);

    /* Keep floating/sticky windows inside viewport bounds after resizes/strut changes */
    double s = l->scale;
    double margin = swm_snap_px(l->outer_margin, s);
    double area_x = swm_snap_px(l->strut_left + margin, s);
    double area_y = swm_snap_px(l->strut_top + margin, s);
    double usable_w = swm_snap_px(l->viewport_w - l->strut_left - l->strut_right - 2.0 * margin, s);
    double usable_h = swm_snap_px(l->viewport_h - l->strut_top - l->strut_bottom - 2.0 * margin, s);
    if (usable_w < 160.0) usable_w = 160.0;
    if (usable_h < 120.0) usable_h = 120.0;

    struct swm_view *v;
    wl_list_for_each(v, &l->floating_views, link) {
        if (v->fullscreen) {
            v->x = 0.0;
            v->y = 0.0;
            v->w = l->viewport_w;
            v->h = l->viewport_h;
            continue;
        }
        if (v->float_maximized) {
            v->x = area_x;
            v->y = area_y;
            v->w = usable_w;
            v->h = usable_h;
            continue;
        }
        if (v->w > l->viewport_w - 24.0) v->w = swm_snap_px(l->viewport_w - 24.0, s);
        if (v->h > l->viewport_h - 24.0) v->h = swm_snap_px(l->viewport_h - 24.0, s);
        if (v->x + v->w > l->viewport_w) v->x = swm_snap_px(l->viewport_w - v->w - 12.0, s);
        if (v->y + v->h > l->viewport_h) v->y = swm_snap_px(l->viewport_h - v->h - 12.0, s);
        if (v->x < 0.0) v->x = 12.0;
        if (v->y < 0.0) v->y = 12.0;
    }
}

static double clamp_camera_x(const struct swm_layout *l, const struct swm_workspace *ws,
                             double target) {
    if (!ws || wl_list_empty(&ws->columns)) {
        return 0.0;
    }
    struct swm_column *last = wl_container_of(ws->columns.prev, last, link);
    double margin = swm_snap_px(l->outer_margin, l->scale);
    double strip_end = last->x + last->w + margin + l->strut_right;
    double max_cam = strip_end - l->viewport_w;
    if (max_cam < 0.0) {
        return 0.0;
    }
    if (target < 0.0) return 0.0;
    if (target > max_cam) return max_cam;
    return target;
}

static void trigger_minimap(struct swm_layout *l) {
    l->last_scroll_ns = swm_now_ns();
    l->minimap_alpha = 1.0;
}

static void ensure_ws_focused_visible(struct swm_layout *l, struct swm_workspace *ws) {
    if (!ws || !ws->focused || !ws->focused->column) {
        if (ws) swm_spring_set_target(&ws->cam_x, 0.0);
        return;
    }
    struct swm_column *col = ws->focused->column;
    double margin = swm_snap_px(l->outer_margin, l->scale);
    double cur = ws->cam_x.target;
    double target = cur;

    if (l->center_mode == SWM_CENTER_ALWAYS) {
        target = col->x + (col->w - l->viewport_w) * 0.5;
    } else {
        double col_left = col->x - margin - l->strut_left;
        double col_right = col->x + col->w + margin + l->strut_right;
        bool off_left = col_left < cur;
        bool off_right = col_right > cur + l->viewport_w;

        if (off_left || off_right) {
            if (l->center_mode == SWM_CENTER_ON_OVERFLOW && col->w < l->viewport_w * 0.85) {
                double centered = col->x + (col->w - l->viewport_w) * 0.5;
                target = clamp_camera_x(l, ws, centered);
            } else {
                target = off_right ? (col_right - l->viewport_w) : col_left;
                target = clamp_camera_x(l, ws, target);
            }
        } else {
            target = clamp_camera_x(l, ws, target);
        }
    }

    target = swm_snap_px(target, l->scale);
    if (fabs(target - ws->cam_x.target) > 0.5) {
        trigger_minimap(l);
    }
    swm_spring_set_target(&ws->cam_x, target);
}

void swm_layout_ensure_focused_visible(struct swm_layout *l) {
    if (!l || !l->active_ws) return;
    ensure_ws_focused_visible(l, l->active_ws);
}

void swm_layout_center_column(struct swm_layout *l) {
    if (!l || !l->active_ws || !l->active_ws->focused || !l->active_ws->focused->column) {
        return;
    }
    struct swm_workspace *ws = l->active_ws;
    struct swm_column *col = ws->focused->column;
    double target = swm_snap_px(col->x + (col->w - l->viewport_w) * 0.5, l->scale);
    trigger_minimap(l);
    swm_spring_set_target(&ws->cam_x, target);
}

static struct swm_column *create_column_in_ws(struct swm_layout *l, struct swm_workspace *ws,
                                              struct wl_list *insert_after) {
    struct swm_column *col = calloc(1, sizeof(*col));
    if (!col) return NULL;
    col->ws = ws;
    wl_list_init(&col->views);
    int def_idx = (l->width_preset_count >= 2 && !l->width_presets[0].is_px &&
                   l->width_presets[0].value < 0.4) ? 1 : 0;
    col->width_preset_idx = def_idx;
    col->width_spec = l->width_presets[def_idx];
    col->view_count = 0;

    wl_list_insert(insert_after, &col->link);
    ws->column_count++;
    return col;
}

void swm_layout_add_view(struct swm_layout *l, struct swm_view *view) {
    if (!l->active_ws) {
        l->active_ws = create_workspace(l);
        if (!l->active_ws) return;
    }
    struct swm_workspace *ws = l->active_ws;
    struct wl_list *after = (ws->focused && ws->focused->column)
        ? &ws->focused->column->link
        : ws->columns.prev;

    struct swm_column *col = create_column_in_ws(l, ws, after);
    if (!col) return;

    view->floating = false;
    view->sticky = false;
    view->float_ws = NULL;
    view->column = col;
    wl_list_insert(&col->views, &view->link);
    col->view_count = 1;
    ws->focused = view;
    l->focused_floating = NULL;

    maintain_dynamic_workspaces(l);
    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

void swm_layout_add_floating(struct swm_layout *l, struct swm_view *view,
                             double w, double h, bool sticky) {
    if (!l || !view) return;
    double s = l->scale;
    double usable_w = l->viewport_w - l->strut_left - l->strut_right - 24.0;
    double usable_h = l->viewport_h - l->strut_top - l->strut_bottom - 24.0;
    if (w < 160.0) w = usable_w * 0.50;
    if (h < 120.0) h = usable_h * 0.55;
    if (w > usable_w) w = usable_w;
    if (h > usable_h) h = usable_h;

    view->column = NULL;
    view->floating = true;
    view->sticky = sticky;
    view->float_ws = sticky ? NULL : l->active_ws;
    view->w = swm_snap_px(w, s);
    view->h = swm_snap_px(h, s);

    if (sticky) {
        /* Place sticky PiP cleanly in the bottom-right corner */
        view->x = swm_snap_px(l->viewport_w - l->strut_right - view->w - 24.0, s);
        view->y = swm_snap_px(l->viewport_h - l->strut_bottom - view->h - 24.0, s);
    } else {
        /* Center normal floating windows */
        view->x = swm_snap_px((l->viewport_w - view->w) * 0.5, s);
        view->y = swm_snap_px((l->viewport_h - view->h) * 0.5, s);
    }

    wl_list_insert(&l->floating_views, &view->link);
    l->focused_floating = view;
    maintain_dynamic_workspaces(l);
}

void swm_layout_add_floating_over_parent(struct swm_layout *l, struct swm_view *view,
                                         double w, double h) {
    if (!l || !view) return;
    swm_layout_add_floating(l, view, w, h, false);

    struct swm_view *pv = view->parent_view;
    if (!pv || !pv->mapped) return;

    double px = 0.0, py = 0.0, pw = 0.0, ph = 0.0;
    if (pv->fullscreen) {
        px = 0.0;
        py = 0.0;
        pw = l->viewport_w;
        ph = l->viewport_h;
    } else if (pv->floating) {
        px = pv->x;
        py = pv->y;
        pw = pv->w;
        ph = pv->h;
    } else if (pv->column && pv->column->ws) {
        double ws_y = (double)pv->column->ws->index * l->viewport_h - l->cam_y.pos;
        px = pv->x - pv->column->ws->cam_x.pos;
        py = pv->y + ws_y;
        pw = pv->w;
        ph = pv->h;
    } else {
        px = pv->x;
        py = pv->y;
        pw = pv->w;
        ph = pv->h;
    }

    double cx = px + (pw - view->w) * 0.5;
    double cy = py + (ph - view->h) * 0.5;

    double min_x = l->strut_left;
    double max_x = l->viewport_w - l->strut_right - view->w;
    double min_y = l->strut_top;
    double max_y = l->viewport_h - l->strut_bottom - view->h;
    if (max_x < min_x) max_x = min_x;
    if (max_y < min_y) max_y = min_y;
    if (cx < min_x) cx = min_x;
    if (cx > max_x) cx = max_x;
    if (cy < min_y) cy = min_y;
    if (cy > max_y) cy = max_y;

    view->x = swm_snap_px(cx, l->scale);
    view->y = swm_snap_px(cy, l->scale);
}

void swm_layout_clear_parent_view(struct swm_layout *l, const struct swm_view *target) {
    if (!l || !target) return;
    struct swm_view *fv;
    wl_list_for_each(fv, &l->floating_views, link) {
        if (fv->parent_view == target) {
            fv->parent_view = NULL;
        }
    }
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (v->parent_view == target) {
                    v->parent_view = NULL;
                }
            }
        }
    }
}

static void scratchpad_drop_view(struct swm_layout *l, struct swm_view *view);

void swm_layout_remove_view(struct swm_layout *l, struct swm_view *view) {
    if (!l || !view) return;
    swm_layout_clear_parent_view(l, view);
    view->fullscreen = false;
    view->float_maximized = false;
    scratchpad_drop_view(l, view);

    if (view->floating) {
        wl_list_remove(&view->link);
        wl_list_init(&view->link);
        view->floating = false;
        view->sticky = false;
        view->float_ws = NULL;
        if (l->focused_floating == view) {
            l->focused_floating = NULL;
            struct swm_view *fv;
            wl_list_for_each(fv, &l->floating_views, link) {
                if (swm_layout_is_view_visible(l, fv)) {
                    l->focused_floating = fv;
                    break;
                }
            }
        }
        maintain_dynamic_workspaces(l);
        return;
    }

    if (!view->column || !view->column->ws) {
        return;
    }
    struct swm_column *col = view->column;
    struct swm_workspace *ws = col->ws;
    bool was_focused = (ws->focused == view);

    struct swm_view *next_focus = NULL;
    if (was_focused) {
        if (col->view_count > 1) {
            struct wl_list *sib = (view->link.next != &col->views)
                ? view->link.next : view->link.prev;
            next_focus = wl_container_of(sib, next_focus, link);
        } else if (ws->column_count > 1) {
            struct wl_list *adj_link = (col->link.next != &ws->columns)
                ? col->link.next : col->link.prev;
            struct swm_column *adj_col = wl_container_of(adj_link, adj_col, link);
            if (!wl_list_empty(&adj_col->views)) {
                next_focus = wl_container_of(adj_col->views.next, next_focus, link);
            }
        }
    }

    wl_list_remove(&view->link);
    wl_list_init(&view->link);
    view->column = NULL;
    col->view_count--;

    if (col->view_count <= 0) {
        wl_list_remove(&col->link);
        free(col);
        ws->column_count--;
    }

    if (was_focused) {
        ws->focused = next_focus;
    }

    bool ws_is_active = (ws == l->active_ws);
    if (ws->column_count > 0) {
        recompute_workspace(l, ws);
    }
    maintain_dynamic_workspaces(l);
    if (ws_is_active && l->active_ws) {
        ensure_ws_focused_visible(l, l->active_ws);
    }
}

void swm_layout_toggle_floating(struct swm_layout *l) {
    struct swm_view *v = swm_layout_focused_view(l);
    if (!v) return;
    if (v->fullscreen) {
        swm_layout_set_fullscreen(l, v, false);
    }

    if (v->floating) {
        swm_layout_remove_view(l, v);
        swm_layout_add_view(l, v);
    } else {
        double w = v->w > 160.0 ? v->w * 0.85 : l->viewport_w * 0.5;
        double h = v->h > 120.0 ? v->h * 0.75 : l->viewport_h * 0.55;
        swm_layout_remove_view(l, v);
        swm_layout_add_floating(l, v, w, h, false);
    }
}

void swm_layout_toggle_sticky(struct swm_layout *l) {
    struct swm_view *v = swm_layout_focused_view(l);
    if (!v) return;
    if (v->fullscreen) {
        swm_layout_set_fullscreen(l, v, false);
    }

    if (v->floating) {
        v->sticky = !v->sticky;
        v->float_ws = v->sticky ? NULL : l->active_ws;
        maintain_dynamic_workspaces(l);
    } else {
        /* Promote tiled window to compact bottom-right sticky PiP */
        double w = l->viewport_w * 0.32;
        if (w < 420.0) w = 420.0;
        double h = w * (9.0 / 16.0);
        swm_layout_remove_view(l, v);
        swm_layout_add_floating(l, v, w, h, true);
    }
}

static void scratchpad_sync_head(struct swm_layout *l) {
    if (!l) return;
    if (l->scratchpad_count <= 0) {
        l->scratchpad_count = 0;
        l->scratchpad_idx = 0;
        l->scratchpad_view = NULL;
        return;
    }
    if (l->scratchpad_idx < 0 || l->scratchpad_idx >= l->scratchpad_count) {
        l->scratchpad_idx = 0;
    }
    l->scratchpad_view = l->scratchpad_views[l->scratchpad_idx];
}

static void scratchpad_drop_view(struct swm_layout *l, struct swm_view *view) {
    if (!l || !view) return;
    view->in_scratchpad = false;
    view->scratchpad_hidden = false;
    for (int i = 0; i < l->scratchpad_count; i++) {
        if (l->scratchpad_views[i] == view) {
            for (int j = i + 1; j < l->scratchpad_count; j++) {
                l->scratchpad_views[j - 1] = l->scratchpad_views[j];
            }
            l->scratchpad_views[--l->scratchpad_count] = NULL;
            if (l->scratchpad_idx >= l->scratchpad_count && l->scratchpad_count > 0) {
                l->scratchpad_idx = l->scratchpad_count - 1;
            }
            break;
        }
    }
    scratchpad_sync_head(l);
}

static void scratchpad_stash_view(struct swm_layout *l, struct swm_view *v, bool hide) {
    if (!l || !v) return;
    if (v->fullscreen) {
        swm_layout_set_fullscreen(l, v, false);
    }
    if (!v->floating) {
        double w = l->viewport_w * 0.6;
        if (w < 480.0) w = 480.0;
        if (w > l->viewport_w - 40.0) w = l->viewport_w - 40.0;
        double h = l->viewport_h * 0.65;
        if (h < 320.0) h = 320.0;
        if (h > l->viewport_h - 40.0) h = l->viewport_h - 40.0;
        swm_layout_remove_view(l, v);
        swm_layout_add_floating(l, v, w, h, true);
        v->x = swm_snap_px((l->viewport_w - v->w) * 0.5, l->scale);
        v->y = swm_snap_px((l->viewport_h - v->h) * 0.5, l->scale);
    } else {
        v->sticky = true;
        v->float_ws = NULL;
        maintain_dynamic_workspaces(l);
    }
    int existing = -1;
    for (int i = 0; i < l->scratchpad_count; i++) {
        if (l->scratchpad_views[i] == v) {
            existing = i;
            break;
        }
    }
    if (existing < 0) {
        if (l->scratchpad_count >= SWM_MAX_SCRATCHPAD) {
            /* Evict oldest entry from scratchpad ring so newest fits cleanly */
            struct swm_view *oldest = l->scratchpad_views[0];
            if (oldest) {
                oldest->in_scratchpad = false;
                oldest->scratchpad_hidden = false;
            }
            for (int j = 1; j < l->scratchpad_count; j++) {
                l->scratchpad_views[j - 1] = l->scratchpad_views[j];
            }
            l->scratchpad_count--;
        }
        existing = l->scratchpad_count++;
        l->scratchpad_views[existing] = v;
    }
    v->in_scratchpad = true;
    v->scratchpad_hidden = hide;
    l->scratchpad_idx = existing;
    scratchpad_sync_head(l);

    if (hide && l->focused_floating == v) {
        l->focused_floating = NULL;
        struct swm_view *fv;
        wl_list_for_each(fv, &l->floating_views, link) {
            if (swm_layout_is_view_visible(l, fv)) {
                l->focused_floating = fv;
                break;
            }
        }
    }
}

void swm_layout_toggle_scratchpad(struct swm_layout *l) {
    if (!l) return;
    scratchpad_sync_head(l);

    struct swm_view *foc = swm_layout_focused_view(l);
    if (foc && foc->in_scratchpad && !foc->scratchpad_hidden) {
        /* Hide currently focused scratchpad window */
        foc->scratchpad_hidden = true;
        for (int i = 0; i < l->scratchpad_count; i++) {
            if (l->scratchpad_views[i] == foc) {
                l->scratchpad_idx = i;
                break;
            }
        }
        scratchpad_sync_head(l);
        if (l->focused_floating == foc) {
            l->focused_floating = NULL;
            struct swm_view *fv;
            wl_list_for_each(fv, &l->floating_views, link) {
                if (swm_layout_is_view_visible(l, fv)) {
                    l->focused_floating = fv;
                    break;
                }
            }
        }
        return;
    }

    if (l->scratchpad_count > 0 && l->scratchpad_view) {
        struct swm_view *sp = l->scratchpad_view;
        sp->scratchpad_hidden = false;
        swm_layout_focus_view(l, sp);
        return;
    }

    if (foc) {
        scratchpad_stash_view(l, foc, true);
    }
}

void swm_layout_scratchpad_add(struct swm_layout *l) {
    if (!l) return;
    struct swm_view *foc = swm_layout_focused_view(l);
    if (!foc) return;
    scratchpad_stash_view(l, foc, true);
}

void swm_layout_scratchpad_next(struct swm_layout *l) {
    if (!l) return;
    scratchpad_sync_head(l);
    if (l->scratchpad_count == 0) return;

    struct swm_view *cur = l->scratchpad_view;
    bool cur_visible = (cur && !cur->scratchpad_hidden);
    if (cur_visible) {
        cur->scratchpad_hidden = true;
        if (l->scratchpad_count > 1) {
            l->scratchpad_idx = (l->scratchpad_idx + 1) % l->scratchpad_count;
        }
    }
    scratchpad_sync_head(l);
    if (l->scratchpad_view) {
        l->scratchpad_view->scratchpad_hidden = false;
        swm_layout_focus_view(l, l->scratchpad_view);
    }
}

void swm_layout_unscratchpad(struct swm_layout *l) {
    if (!l) return;
    scratchpad_sync_head(l);
    struct swm_view *foc = swm_layout_focused_view(l);
    struct swm_view *target = (foc && foc->in_scratchpad) ? foc : l->scratchpad_view;
    if (!target) return;
    scratchpad_drop_view(l, target);
    swm_layout_focus_view(l, target);
}

struct swm_view *swm_layout_find_view_by_id(const struct swm_layout *l, uint32_t id) {
    if (!l || id == 0) return NULL;
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (v->mapped && v->id == id) return v;
            }
        }
    }
    struct swm_view *fv;
    wl_list_for_each(fv, &l->floating_views, link) {
        if (fv->mapped && fv->id == id) return fv;
    }
    return NULL;
}

static struct swm_workspace *get_or_create_ws_index(struct swm_layout *l, int target_idx) {
    if (target_idx < 0) target_idx = 0;
    if (target_idx > 16) target_idx = 16;
    while (l->workspace_count <= target_idx) {
        if (!create_workspace(l)) break;
    }
    reindex_workspaces(l);
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        if (ws->index == target_idx) return ws;
    }
    return l->active_ws;
}

void swm_layout_apply_view_rules(struct swm_layout *l, const struct swm_config *cfg,
                                 struct swm_view *view) {
    if (!l || !cfg || !view || view->rules_applied) return;
    const struct swm_window_rule *r = swm_config_match_rule(cfg, view->app_id, view->title);
    if (!r) return;
    view->rules_applied = true;

    double usable_w = l->viewport_w - l->strut_left - l->strut_right - 2.0 * l->outer_margin;
    double usable_h = l->viewport_h - l->strut_top - l->strut_bottom - 2.0 * l->outer_margin;

    if (r->has_workspace && !r->sticky && view->column && view->column->ws &&
        view->column->ws->index != r->workspace) {
        /* Remove first so workspace pruning runs before resolving target workspace */
        swm_layout_remove_view(l, view);
        struct swm_workspace *dst = get_or_create_ws_index(l, r->workspace);
        if (dst) {
            l->active_ws = dst;
        }
        swm_layout_add_view(l, view);
    }

    bool want_float = (r->has_floating && r->floating) || (r->has_sticky && r->sticky);
    if (want_float) {
        double fw = r->has_width
            ? (r->width.is_px ? r->width.value : usable_w * r->width.value)
            : (r->sticky ? 560.0 : usable_w * 0.5);
        double fh = r->has_height
            ? (r->height.is_px ? r->height.value : usable_h * r->height.value)
            : (r->sticky ? 315.0 : usable_h * 0.55);
        if (view->column || view->floating) {
            swm_layout_remove_view(l, view);
        }
        swm_layout_add_floating(l, view, fw, fh, r->has_sticky && r->sticky);
        return;
    }

    if (view->column && r->has_width) {
        view->column->width_spec = r->width;
        recompute_workspace(l, view->column->ws);
        ensure_ws_focused_visible(l, view->column->ws);
    }
    if (view->column && r->has_center && r->center) {
        swm_layout_center_column(l);
    }
}

void swm_layout_focus_view(struct swm_layout *l, struct swm_view *view) {
    if (!l || !view) return;
    if (view->floating) {
        /* Raise to top of floating z-order */
        wl_list_remove(&view->link);
        wl_list_insert(&l->floating_views, &view->link);
        if (!view->sticky && view->float_ws && l->active_ws != view->float_ws) {
            l->active_ws = view->float_ws;
            maintain_dynamic_workspaces(l);
        }
        l->focused_floating = view;
        return;
    }
    if (!view->column || !view->column->ws) return;
    l->focused_floating = NULL;
    struct swm_workspace *target_ws = view->column->ws;
    if (l->active_ws != target_ws) {
        l->active_ws = target_ws;
        maintain_dynamic_workspaces(l);
    }
    target_ws->focused = view;
    ensure_ws_focused_visible(l, target_ws);
}

void swm_layout_focus_dir(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws) return;
    l->focused_floating = NULL;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) {
        return;
    }
    struct swm_column *cur = ws->focused->column;
    struct wl_list *target_link = (dir > 0) ? cur->link.next : cur->link.prev;
    if (target_link == &ws->columns) return;
    struct swm_column *next_col = wl_container_of(target_link, next_col, link);
    if (!wl_list_empty(&next_col->views)) {
        struct swm_view *v = wl_container_of(next_col->views.next, v, link);
        ws->focused = v;
        ensure_ws_focused_visible(l, ws);
    }
}

void swm_layout_switch_workspace(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws || dir == 0) return;
    struct wl_list *target_link = (dir > 0)
        ? l->active_ws->link.next
        : l->active_ws->link.prev;
    if (target_link == &l->workspaces) return;
    l->active_ws = wl_container_of(target_link, l->active_ws, link);
    if (l->focused_floating && !l->focused_floating->sticky &&
        l->focused_floating->float_ws != l->active_ws) {
        l->focused_floating = NULL;
    }
    maintain_dynamic_workspaces(l);
    trigger_minimap(l);
    ensure_ws_focused_visible(l, l->active_ws);
}

bool swm_layout_focus_workspace(struct swm_layout *l, int index) {
    if (!l || index < 0) return false;
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        if (ws->index == index) {
            if (l->active_ws == ws) return true;
            l->active_ws = ws;
            if (l->focused_floating && !l->focused_floating->sticky &&
                l->focused_floating->float_ws != l->active_ws) {
                l->focused_floating = NULL;
            }
            maintain_dynamic_workspaces(l);
            trigger_minimap(l);
            ensure_ws_focused_visible(l, l->active_ws);
            return true;
        }
    }
    return false;
}

bool swm_layout_focus_column(struct swm_layout *l, int index) {
    if (!l || !l->active_ws || index < 0) return false;
    struct swm_workspace *ws = l->active_ws;
    int i = 0;
    struct swm_column *col;
    wl_list_for_each(col, &ws->columns, link) {
        if (i == index) {
            if (!wl_list_empty(&col->views)) {
                struct swm_view *v = wl_container_of(col->views.next, v, link);
                l->focused_floating = NULL;
                ws->focused = v;
                ensure_ws_focused_visible(l, ws);
                return true;
            }
            return false;
        }
        i++;
    }
    return false;
}

void swm_layout_focus_vert(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws || dir == 0) return;
    l->focused_floating = NULL;
    struct swm_workspace *ws = l->active_ws;
    if (ws->focused && ws->focused->column && ws->focused->column->view_count > 1) {
        struct swm_column *col = ws->focused->column;
        struct wl_list *sib = (dir > 0) ? ws->focused->link.next : ws->focused->link.prev;
        if (sib != &col->views) {
            struct swm_view *v = wl_container_of(sib, v, link);
            ws->focused = v;
            return;
        }
    }
    swm_layout_switch_workspace(l, dir);
}

void swm_layout_move_column(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws || l->focused_floating) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) return;
    struct swm_column *col = ws->focused->column;
    if (dir > 0) {
        if (col->link.next == &ws->columns) return;
        struct wl_list *after = col->link.next;
        wl_list_remove(&col->link);
        wl_list_insert(after, &col->link);
    } else if (dir < 0) {
        if (col->link.prev == &ws->columns) return;
        struct wl_list *before = col->link.prev->prev;
        wl_list_remove(&col->link);
        wl_list_insert(before, &col->link);
    }
    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

void swm_layout_move_to_workspace(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws || dir == 0) return;
    struct swm_view *view = swm_layout_focused_view(l);
    if (!view || view->sticky) return;

    struct swm_workspace *src_ws = l->active_ws;
    struct wl_list *dst_link = (dir > 0) ? src_ws->link.next : src_ws->link.prev;
    if (dst_link == &l->workspaces) return;
    struct swm_workspace *dst_ws = wl_container_of(dst_link, dst_ws, link);

    if (view->floating) {
        view->float_ws = dst_ws;
        l->active_ws = dst_ws;
        maintain_dynamic_workspaces(l);
        trigger_minimap(l);
        return;
    }

    /* Pin active_ws to dst_ws BEFORE removing so maintain_dynamic_workspaces never frees dst_ws */
    l->active_ws = dst_ws;
    swm_layout_remove_view(l, view);
    swm_layout_add_view(l, view);
    trigger_minimap(l);
}

bool swm_layout_move_to_workspace_index(struct swm_layout *l, int index) {
    if (!l || !l->active_ws || index < 0 || index > 16) return false;
    struct swm_view *view = swm_layout_focused_view(l);
    if (!view || view->sticky) return false;

    struct swm_workspace *dst_ws = get_or_create_ws_index(l, index);
    if (!dst_ws || dst_ws == l->active_ws) return false;

    if (view->floating) {
        view->float_ws = dst_ws;
        l->active_ws = dst_ws;
        maintain_dynamic_workspaces(l);
        trigger_minimap(l);
        return true;
    }

    l->active_ws = dst_ws;
    swm_layout_remove_view(l, view);
    swm_layout_add_view(l, view);
    trigger_minimap(l);
    return true;
}

void swm_layout_consume_window(struct swm_layout *l) {
    if (!l || !l->active_ws || l->focused_floating) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) return;
    struct swm_column *dst_col = ws->focused->column;
    struct wl_list *src_link = (dst_col->link.next != &ws->columns)
        ? dst_col->link.next : dst_col->link.prev;
    if (src_link == &ws->columns) return;

    struct swm_column *src_col = wl_container_of(src_link, src_col, link);
    if (wl_list_empty(&src_col->views)) return;

    struct swm_view *stolen = wl_container_of(src_col->views.next, stolen, link);
    wl_list_remove(&stolen->link);
    src_col->view_count--;

    stolen->column = dst_col;
    wl_list_insert(dst_col->views.prev, &stolen->link);
    dst_col->view_count++;

    if (src_col->view_count <= 0) {
        wl_list_remove(&src_col->link);
        free(src_col);
        ws->column_count--;
    }

    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

void swm_layout_expel_window(struct swm_layout *l) {
    if (!l || !l->active_ws || l->focused_floating) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->focused->column->view_count < 2) return;
    struct swm_view *view = ws->focused;
    struct swm_column *old_col = view->column;

    struct swm_column *new_col = create_column_in_ws(l, ws, &old_col->link);
    if (!new_col) return;

    wl_list_remove(&view->link);
    old_col->view_count--;

    view->column = new_col;
    wl_list_insert(&new_col->views, &view->link);
    new_col->view_count = 1;
    ws->focused = view;

    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

void swm_layout_cycle_width(struct swm_layout *l) {
    if (!l || !l->active_ws || l->focused_floating ||
        !l->active_ws->focused || !l->active_ws->focused->column) {
        return;
    }
    if (l->width_preset_count <= 0) return;

    struct swm_workspace *ws = l->active_ws;
    struct swm_column *col = ws->focused->column;
    col->maximized = false;
    col->width_preset_idx = (col->width_preset_idx + 1) % l->width_preset_count;
    col->width_spec = l->width_presets[col->width_preset_idx];
    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

struct swm_view *swm_layout_fullscreen_view(const struct swm_layout *l) {
    if (!l) return NULL;
    return l->cached_fullscreen_view;
}

void swm_layout_set_fullscreen(struct swm_layout *l, struct swm_view *view, bool fullscreen) {
    if (!l || !view || view->fullscreen == fullscreen) return;

    if (fullscreen) {
        struct swm_workspace *target_ws = view->floating
            ? (view->sticky ? l->active_ws : view->float_ws)
            : (view->column ? view->column->ws : l->active_ws);

        struct swm_view *fv;
        wl_list_for_each(fv, &l->floating_views, link) {
            if (fv != view && fv->fullscreen &&
                (fv->sticky || fv->float_ws == target_ws)) {
                fv->fullscreen = false;
            }
        }
        if (target_ws) {
            struct swm_column *col;
            wl_list_for_each(col, &target_ws->columns, link) {
                struct swm_view *v;
                wl_list_for_each(v, &col->views, link) {
                    if (v != view && v->fullscreen) {
                        v->fullscreen = false;
                    }
                }
            }
        }
        view->fullscreen = true;
        if (l->overview_active) {
            swm_layout_set_overview(l, false);
        }
    } else {
        view->fullscreen = false;
    }

    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_toggle_fullscreen(struct swm_layout *l) {
    struct swm_view *v = swm_layout_focused_view(l);
    if (!v) return;
    swm_layout_set_fullscreen(l, v, !v->fullscreen);
}

void swm_layout_set_view_maximized(struct swm_layout *l, struct swm_view *view, bool maximized) {
    if (!l || !view) return;
    if (view->fullscreen) {
        swm_layout_set_fullscreen(l, view, false);
    }

    if (view->floating) {
        if (view->float_maximized == maximized) return;
        if (maximized) {
            view->saved_float_x = view->x;
            view->saved_float_y = view->y;
            view->saved_float_w = view->w;
            view->saved_float_h = view->h;
            view->float_maximized = true;
        } else {
            view->float_maximized = false;
            if (view->saved_float_w >= 160.0 && view->saved_float_h >= 120.0) {
                view->x = view->saved_float_x;
                view->y = view->saved_float_y;
                view->w = view->saved_float_w;
                view->h = view->saved_float_h;
            }
        }
        swm_layout_recompute(l);
        return;
    }

    if (!view->column || !view->column->ws) return;
    struct swm_column *col = view->column;
    if (col->maximized == maximized) return;

    if (maximized) {
        col->saved_width_spec = col->width_spec;
        col->maximized = true;
        col->width_spec = (struct swm_width_preset){ 1.0, false };
    } else {
        col->maximized = false;
        col->width_spec = col->saved_width_spec.value > 0.0
            ? col->saved_width_spec
            : (struct swm_width_preset){ 0.5, false };
    }
    recompute_workspace(l, col->ws);
    ensure_ws_focused_visible(l, col->ws);
}

void swm_layout_maximize_column(struct swm_layout *l) {
    struct swm_view *v = swm_layout_focused_view(l);
    if (!v) return;
    bool is_max = v->floating ? v->float_maximized : (v->column && v->column->maximized);
    swm_layout_set_view_maximized(l, v, !is_max);
}

void swm_layout_resize_view(struct swm_layout *l, struct swm_view *view,
                            double new_w, double new_h) {
    if (!l || !view || view->fullscreen) return;
    double s = l->scale;
    double margin = swm_snap_px(l->outer_margin, s);
    double usable_w = swm_snap_px(l->viewport_w - l->strut_left - l->strut_right - 2.0 * margin, s);
    if (usable_w < 160.0) usable_w = 160.0;

    if (view->floating) {
        double max_w = l->viewport_w - 24.0;
        double max_h = l->viewport_h - 24.0;
        if (max_w < 160.0) max_w = 160.0;
        if (max_h < 120.0) max_h = 120.0;
        if (new_w < 160.0) new_w = 160.0;
        if (new_w > max_w) new_w = max_w;
        if (new_h < 120.0) new_h = 120.0;
        if (new_h > max_h) new_h = max_h;

        view->float_maximized = false;
        view->w = swm_snap_px(new_w, s);
        view->h = swm_snap_px(new_h, s);
        if (view->x + view->w > l->viewport_w) {
            view->x = swm_snap_px(l->viewport_w - view->w, s);
            if (view->x < 0.0) view->x = 0.0;
        }
        if (view->y + view->h > l->viewport_h) {
            view->y = swm_snap_px(l->viewport_h - view->h, s);
            if (view->y < 0.0) view->y = 0.0;
        }
        return;
    }

    if (!view->column || !view->column->ws) return;
    if (new_w < 160.0) new_w = 160.0;
    if (new_w > usable_w) new_w = usable_w;

    struct swm_column *col = view->column;
    col->maximized = false;
    col->width_spec.value = swm_snap_px(new_w, s);
    col->width_spec.is_px = true;
    recompute_workspace(l, col->ws);
    ensure_ws_focused_visible(l, col->ws);
}

void swm_layout_resize_focused(struct swm_layout *l, double dw, double dh) {
    struct swm_view *v = swm_layout_focused_view(l);
    if (!v || v->fullscreen) return;
    swm_layout_resize_view(l, v, v->w + dw, v->h + dh);
}

void swm_layout_set_overview(struct swm_layout *l, bool active) {
    if (!l) return;
    l->overview_active = active;
    swm_spring_set_target(&l->overview_zoom, active ? SWM_OVERVIEW_ZOOM : 1.0);
}

void swm_layout_toggle_overview(struct swm_layout *l) {
    if (!l) return;
    swm_layout_set_overview(l, !l->overview_active);
}

void swm_layout_scroll_delta(struct swm_layout *l, double dx) {
    if (!l || !l->active_ws) return;
    struct swm_workspace *ws = l->active_ws;
    double target = clamp_camera_x(l, ws, ws->cam_x.target + dx);
    trigger_minimap(l);
    swm_spring_set_target(&ws->cam_x, swm_snap_px(target, l->scale));
}

bool swm_layout_is_view_visible(const struct swm_layout *l, const struct swm_view *v) {
    if (!l || !v || v->scratchpad_hidden) return false;
    /* When a mapped fullscreen view covers the active workspace, occluded views behind it are not visible */
    if (!l->overview_active && l->overview_zoom.pos > 0.98) {
        struct swm_view *fs = swm_layout_fullscreen_view_for_ws(l, l->active_ws);
        if (fs && fs->mapped) {
            return v == fs;
        }
    }
    if (v->floating) {
        return v->sticky || (l->active_ws != NULL && v->float_ws == l->active_ws);
    }
    return v->column && swm_layout_is_column_visible(l, v->column);
}

struct swm_view *swm_layout_view_at(struct swm_layout *l, double screen_x, double screen_y,
                                    double *out_sx, double *out_sy) {
    if (!l || !l->active_ws) return NULL;

    /* 0. Active fullscreen view covers the entire output when not in Overview */
    if (!l->overview_active && l->overview_zoom.pos > 0.95) {
        struct swm_view *fs = swm_layout_fullscreen_view(l);
        if (fs) {
            double gx = fs->has_geom ? (double)fs->geom_x : 0.0;
            double gy = fs->has_geom ? (double)fs->geom_y : 0.0;
            if (out_sx) *out_sx = screen_x + gx;
            if (out_sy) *out_sy = screen_y + gy;
            return fs;
        }
    }

    /* 1. Check floating & sticky views front-to-back first when not in Overview */
    if (!l->overview_active && l->overview_zoom.pos > 0.95) {
        struct swm_view *fv;
        wl_list_for_each(fv, &l->floating_views, link) {
            if (!swm_layout_is_view_visible(l, fv)) continue;
            if (screen_x >= fv->x && screen_x <= fv->x + fv->w &&
                screen_y >= fv->y && screen_y <= fv->y + fv->h) {
                double gx = fv->has_geom ? (double)fv->geom_x : 0.0;
                double gy = fv->has_geom ? (double)fv->geom_y : 0.0;
                if (out_sx) *out_sx = (screen_x - fv->x) + gx;
                if (out_sy) *out_sy = (screen_y - fv->y) + gy;
                return fv;
            }
        }
    }

    /* 2. Tiled columns via inverse center-anchored zoom transform across all workspaces */
    double zoom = l->overview_zoom.pos > 0.05 ? l->overview_zoom.pos : 1.0;
    double cx = l->viewport_w * 0.5;
    double cy = l->viewport_h * 0.5;
    double vp_x = cx + (screen_x - cx) / zoom;
    double vp_y = cy + (screen_y - cy) / zoom;
    double world_y = vp_y + l->cam_y.pos;

    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        double ws_top = (double)ws->index * l->viewport_h;
        double local_y = world_y - ws_top;
        if (local_y < 0.0 || local_y > l->viewport_h) continue;

        double world_x = vp_x + ws->cam_x.pos;
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            if (world_x < col->x || world_x > col->x + col->w) continue;
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (local_y >= v->y && local_y <= v->y + v->h) {
                    double gx = v->has_geom ? (double)v->geom_x : 0.0;
                    double gy = v->has_geom ? (double)v->geom_y : 0.0;
                    if (out_sx) *out_sx = (world_x - v->x) + gx;
                    if (out_sy) *out_sy = (local_y - v->y) + gy;
                    return v;
                }
            }
        }
    }
    return NULL;
}

bool swm_layout_is_column_visible(const struct swm_layout *l, const struct swm_column *col) {
    if (!l || !col || !col->ws) return false;
    double zoom = l->overview_zoom.pos > 0.05 ? l->overview_zoom.pos : 1.0;

    double half_vh = (l->viewport_h * 0.5) / zoom;
    double view_top = l->cam_y.pos + l->viewport_h * 0.5 - half_vh - 32.0;
    double view_bot = l->cam_y.pos + l->viewport_h * 0.5 + half_vh + 32.0;
    double ws_top = (double)col->ws->index * l->viewport_h;
    double ws_bot = ws_top + l->viewport_h;
    if (ws_bot < view_top || ws_top > view_bot) return false;

    double half_vw = (l->viewport_w * 0.5) / zoom;
    double view_l = col->ws->cam_x.pos + l->viewport_w * 0.5 - half_vw - 32.0;
    double view_r = col->ws->cam_x.pos + l->viewport_w * 0.5 + half_vw + 32.0;
    return (col->x + col->w >= view_l) && (col->x <= view_r);
}

bool swm_layout_tick(struct swm_layout *l, double dt_sec, uint64_t now_ns, int *out_next_ms) {
    bool visual_change = false;
    if (swm_spring_step(&l->cam_y, dt_sec)) visual_change = true;
    if (swm_spring_step(&l->overview_zoom, dt_sec)) visual_change = true;

    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        if (swm_spring_step(&ws->cam_x, dt_sec)) {
            visual_change = true;
        }
    }

    int next_ms = visual_change ? 8 : 0;

    if (!visual_change && l->minimap_alpha > 0.0) {
        uint64_t elapsed_ms = (now_ns > l->last_scroll_ns)
            ? (now_ns - l->last_scroll_ns) / 1000000ULL : 0;
        if (elapsed_ms >= 500) {
            l->minimap_alpha -= dt_sec * 3.5;
            if (l->minimap_alpha <= 0.0) l->minimap_alpha = 0.0;
            visual_change = true;
            next_ms = (l->minimap_alpha > 0.0) ? 8 : 0;
        } else {
            int rem = (int)(500 - elapsed_ms);
            next_ms = rem > 1 ? rem : 1;
        }
    }

    if (out_next_ms) *out_next_ms = next_ms;
    return visual_change;
}
