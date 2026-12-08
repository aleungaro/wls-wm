#include "server.h"
#include <math.h>
#include <stdlib.h>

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

static void maintain_dynamic_workspaces(struct swm_layout *l) {
    /* 1. Prune empty intermediate workspaces (keep active_ws and the final trailing empty ws) */
    struct swm_workspace *ws, *tmp;
    wl_list_for_each_safe(ws, tmp, &l->workspaces, link) {
        bool is_last = (ws->link.next == &l->workspaces);
        if (ws->column_count == 0 && ws != l->active_ws && !is_last) {
            wl_list_remove(&ws->link);
            free(ws);
            l->workspace_count--;
        }
    }

    /* 2. Always keep one empty workspace at the bottom (niri dynamic workspace invariant) */
    if (wl_list_empty(&l->workspaces)) {
        l->active_ws = create_workspace(l);
    } else {
        struct swm_workspace *last = wl_container_of(l->workspaces.prev, last, link);
        if (last->column_count > 0) {
            create_workspace(l);
        }
    }

    reindex_workspaces(l);
}

void swm_layout_init(struct swm_layout *l, double vw, double vh, double scale) {
    wl_list_init(&l->workspaces);
    l->workspace_count = 0;
    l->active_ws = NULL;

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
}

void swm_layout_apply_config(struct swm_layout *l, const struct swm_config *cfg) {
    if (!l || !cfg) return;
    l->center_mode = cfg->center_mode;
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
    return (l && l->active_ws) ? l->active_ws->focused : NULL;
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
    double usable_w = swm_snap_px(l->viewport_w - 2.0 * margin, s);
    double usable_h = swm_snap_px(l->viewport_h - 2.0 * margin, s);
    if (usable_w < 100.0) usable_w = 100.0;
    if (usable_h < 100.0) usable_h = 100.0;

    double cursor_x = margin;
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
        double cursor_y = margin;

        int idx = 0;
        struct swm_view *v;
        wl_list_for_each(v, &col->views, link) {
            double vh_i = (idx == n - 1)
                ? swm_snap_px(margin + usable_h - cursor_y, s)
                : each_h;
            v->x = col->x;
            v->y = swm_snap_px(cursor_y, s);
            v->w = col->w;
            v->h = vh_i > 64.0 ? vh_i : 64.0;
            cursor_y += v->h + gap;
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
}

static double clamp_camera_x(const struct swm_layout *l, const struct swm_workspace *ws,
                             double target) {
    if (!ws || wl_list_empty(&ws->columns)) {
        return 0.0;
    }
    struct swm_column *last = wl_container_of(ws->columns.prev, last, link);
    double margin = swm_snap_px(l->outer_margin, l->scale);
    double strip_end = last->x + last->w + margin;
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
        /* Allow true dead-center positioning even on ultrawides with 1 column */
        target = col->x + (col->w - l->viewport_w) * 0.5;
    } else {
        double col_left = col->x - margin;
        double col_right = col->x + col->w + margin;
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
    /* Start new columns at preset index 1 (50%) if 4 presets exist, else index 0 */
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

    view->column = col;
    wl_list_insert(&col->views, &view->link);
    col->view_count = 1;
    ws->focused = view;

    maintain_dynamic_workspaces(l);
    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
}

void swm_layout_remove_view(struct swm_layout *l, struct swm_view *view) {
    if (!view || !view->column || !view->column->ws) {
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

    /* Recompute BEFORE maintain_dynamic_workspaces, which may free empty inactive ws */
    bool ws_is_active = (ws == l->active_ws);
    if (ws->column_count > 0) {
        recompute_workspace(l, ws);
    }
    maintain_dynamic_workspaces(l);
    if (ws_is_active && l->active_ws) {
        ensure_ws_focused_visible(l, l->active_ws);
    }
}

void swm_layout_focus_view(struct swm_layout *l, struct swm_view *view) {
    if (!l || !view || !view->column || !view->column->ws) return;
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
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) {
        return;
    }
    struct swm_column *cur = ws->focused->column;
    struct wl_list *target_link = (dir > 0) ? cur->link.next : cur->link.prev;
    if (target_link == &ws->columns) {
        return;
    }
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
    if (target_link == &l->workspaces) {
        return;
    }
    struct swm_workspace *next_ws = wl_container_of(target_link, next_ws, link);
    l->active_ws = next_ws;
    maintain_dynamic_workspaces(l);
    trigger_minimap(l);
    ensure_ws_focused_visible(l, l->active_ws);
}

void swm_layout_focus_vert(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws || dir == 0) return;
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
    /* At top/bottom of column (or empty workspace): glide smoothly to adjacent workspace */
    swm_layout_switch_workspace(l, dir);
}

void swm_layout_move_column(struct swm_layout *l, int dir) {
    if (!l || !l->active_ws) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) {
        return;
    }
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
    if (!l || !l->active_ws || !l->active_ws->focused || dir == 0) return;
    struct swm_workspace *src_ws = l->active_ws;
    struct wl_list *dst_link = (dir > 0) ? src_ws->link.next : src_ws->link.prev;
    if (dst_link == &l->workspaces) {
        return;
    }
    struct swm_workspace *dst_ws = wl_container_of(dst_link, dst_ws, link);
    struct swm_view *view = src_ws->focused;

    /* Remove from source workspace */
    swm_layout_remove_view(l, view);

    /* Switch active workspace and insert into destination */
    l->active_ws = dst_ws;
    swm_layout_add_view(l, view);
    trigger_minimap(l);
}

void swm_layout_consume_window(struct swm_layout *l) {
    if (!l || !l->active_ws) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->column_count < 2) {
        return;
    }
    struct swm_column *dst_col = ws->focused->column;
    struct wl_list *src_link = (dst_col->link.next != &ws->columns)
        ? dst_col->link.next
        : dst_col->link.prev;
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
    if (!l || !l->active_ws) return;
    struct swm_workspace *ws = l->active_ws;
    if (!ws->focused || !ws->focused->column || ws->focused->column->view_count < 2) {
        return;
    }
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
    if (!l || !l->active_ws || !l->active_ws->focused || !l->active_ws->focused->column) {
        return;
    }
    if (l->width_preset_count <= 0) return;

    struct swm_workspace *ws = l->active_ws;
    struct swm_column *col = ws->focused->column;
    col->width_preset_idx = (col->width_preset_idx + 1) % l->width_preset_count;
    col->width_spec = l->width_presets[col->width_preset_idx];
    recompute_workspace(l, ws);
    ensure_ws_focused_visible(l, ws);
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

struct swm_view *swm_layout_view_at(struct swm_layout *l, double screen_x, double screen_y,
                                    double *out_sx, double *out_sy) {
    if (!l || !l->active_ws) return NULL;
    double zoom = l->overview_zoom.pos > 0.05 ? l->overview_zoom.pos : 1.0;

    /* Inverse center-anchored zoom transform from screen space -> active-viewport logical space */
    double cx = l->viewport_w * 0.5;
    double cy = l->viewport_h * 0.5;
    double vp_x = cx + (screen_x - cx) / zoom;
    double vp_y = cy + (screen_y - cy) / zoom;
    double world_y = vp_y + l->cam_y.pos;

    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        double ws_top = (double)ws->index * l->viewport_h;
        double local_y = world_y - ws_top;
        if (local_y < 0.0 || local_y > l->viewport_h) {
            continue;
        }
        double world_x = vp_x + ws->cam_x.pos;
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            if (world_x < col->x || world_x > col->x + col->w) {
                continue;
            }
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (local_y >= v->y && local_y <= v->y + v->h) {
                    if (out_sx) *out_sx = world_x - v->x;
                    if (out_sy) *out_sy = local_y - v->y;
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

    /* Vertical visibility check */
    double half_vh = (l->viewport_h * 0.5) / zoom;
    double view_top = l->cam_y.pos + l->viewport_h * 0.5 - half_vh - 32.0;
    double view_bot = l->cam_y.pos + l->viewport_h * 0.5 + half_vh + 32.0;
    double ws_top = (double)col->ws->index * l->viewport_h;
    double ws_bot = ws_top + l->viewport_h;
    if (ws_bot < view_top || ws_top > view_bot) {
        return false;
    }

    /* Horizontal visibility check */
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
            if (l->minimap_alpha <= 0.0) {
                l->minimap_alpha = 0.0;
            }
            visual_change = true;
            next_ms = (l->minimap_alpha > 0.0) ? 8 : 0;
        } else {
            int rem = (int)(500 - elapsed_ms);
            next_ms = rem > 1 ? rem : 1;
        }
    }

    if (out_next_ms) {
        *out_next_ms = next_ms;
    }
    return visual_change;
}
