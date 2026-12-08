#include "server.h"
#include <math.h>
#include <stdlib.h>

static const double WIDTH_PRESETS[] = { 0.5, 0.6666666667, 1.0 };
static const int NUM_WIDTH_PRESETS = (int)(sizeof(WIDTH_PRESETS) / sizeof(WIDTH_PRESETS[0]));

double swm_snap_px(double logical, double scale) {
    if (scale <= 0.0) {
        scale = 1.0;
    }
    return round(logical * scale) / scale;
}

void swm_layout_init(struct swm_layout *l, double vw, double vh, double scale) {
    wl_list_init(&l->columns);
    l->column_count = 0;
    l->focused = NULL;
    l->center_mode = SWM_CENTER_ON_OVERFLOW;

    l->viewport_w = vw > 0.0 ? vw : 1280.0;
    l->viewport_h = vh > 0.0 ? vh : 720.0;
    l->scale = scale > 0.0 ? scale : 1.0;
    l->gap = 12.0;
    l->outer_margin = 12.0;
    l->focus_ring_w = 3.0;
    l->corner_radius = 10.0;

    l->minimap_alpha = 0.0;
    l->last_scroll_ns = 0;

    /* Critically damped spring matching niri's crisp desktop feel */
    swm_spring_init(&l->camera, 0.0, 800.0, 1.0, 0.05);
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
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_recompute(struct swm_layout *l) {
    double s = l->scale;
    double gap = swm_snap_px(l->gap, s);
    double margin = swm_snap_px(l->outer_margin, s);
    double usable_w = swm_snap_px(l->viewport_w - 2.0 * margin, s);
    double usable_h = swm_snap_px(l->viewport_h - 2.0 * margin, s);
    if (usable_w < 100.0) usable_w = 100.0;
    if (usable_h < 100.0) usable_h = 100.0;

    double cursor_x = margin;
    struct swm_column *col;
    wl_list_for_each(col, &l->columns, link) {
        double col_w = swm_snap_px(usable_w * col->width_proportion, s);
        if (col_w < 160.0) col_w = 160.0;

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

static double clamp_camera_target(const struct swm_layout *l, double target) {
    if (wl_list_empty(&l->columns)) {
        return 0.0;
    }
    struct swm_column *last = wl_container_of(l->columns.prev, last, link);
    double margin = swm_snap_px(l->outer_margin, l->scale);
    double strip_end = last->x + last->w + margin;
    double max_cam = strip_end - l->viewport_w;
    if (max_cam < 0.0) {
        /* Strip narrower than viewport: center strip nicely or anchor at 0 */
        return 0.0;
    }
    if (target < 0.0) return 0.0;
    if (target > max_cam) return max_cam;
    return target;
}

void swm_layout_ensure_focused_visible(struct swm_layout *l) {
    if (!l->focused || !l->focused->column) {
        swm_spring_set_target(&l->camera, 0.0);
        return;
    }
    struct swm_column *col = l->focused->column;
    double margin = swm_snap_px(l->outer_margin, l->scale);
    double cur = l->camera.target;
    double target = cur;

    if (l->center_mode == SWM_CENTER_ALWAYS) {
        target = col->x + (col->w - l->viewport_w) * 0.5;
    } else {
        double col_left = col->x - margin;
        double col_right = col->x + col->w + margin;
        bool off_left = col_left < cur;
        bool off_right = col_right > cur + l->viewport_w;

        if (off_left || off_right) {
            if (l->center_mode == SWM_CENTER_ON_OVERFLOW && col->w < l->viewport_w * 0.85) {
                /* Bring into view cleanly; center if jumping across multiple columns */
                if (off_right) {
                    target = col_right - l->viewport_w;
                } else {
                    target = col_left;
                }
            } else {
                if (off_right) {
                    target = col_right - l->viewport_w;
                } else {
                    target = col_left;
                }
            }
        }
    }

    target = swm_snap_px(clamp_camera_target(l, target), l->scale);
    if (fabs(target - l->camera.target) > 0.5) {
        l->last_scroll_ns = swm_now_ns();
        l->minimap_alpha = 1.0;
    }
    swm_spring_set_target(&l->camera, target);
}

void swm_layout_add_view(struct swm_layout *l, struct swm_view *view) {
    struct swm_column *col = calloc(1, sizeof(*col));
    if (!col) {
        return;
    }
    wl_list_init(&col->views);
    col->width_preset_idx = 0; /* Default 50% width */
    col->width_proportion = WIDTH_PRESETS[0];
    col->view_count = 1;

    view->column = col;
    wl_list_insert(&col->views, &view->link);

    /* Insert to the right of focused column (niri spatial constancy rule) */
    if (l->focused && l->focused->column) {
        wl_list_insert(&l->focused->column->link, &col->link);
    } else {
        wl_list_insert(l->columns.prev, &col->link);
    }

    l->column_count++;
    l->focused = view;
    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_remove_view(struct swm_layout *l, struct swm_view *view) {
    if (!view || !view->column) {
        return;
    }
    struct swm_column *col = view->column;
    bool was_focused = (l->focused == view);

    /* Choose replacement focus before unlinking */
    struct swm_view *next_focus = NULL;
    if (was_focused) {
        if (col->view_count > 1) {
            struct wl_list *sib = (view->link.next != &col->views)
                ? view->link.next : view->link.prev;
            next_focus = wl_container_of(sib, next_focus, link);
        } else if (l->column_count > 1) {
            struct wl_list *adj_link = (col->link.next != &l->columns)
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
        l->column_count--;
    }

    if (was_focused) {
        l->focused = next_focus;
    }

    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_focus_dir(struct swm_layout *l, int dir) {
    if (!l->focused || !l->focused->column || l->column_count < 2) {
        return;
    }
    struct swm_column *cur = l->focused->column;
    struct wl_list *target_link = (dir > 0) ? cur->link.next : cur->link.prev;
    if (target_link == &l->columns) {
        return; /* Non-wrapping strip edge preserves spatial mental map */
    }
    struct swm_column *next_col = wl_container_of(target_link, next_col, link);
    if (!wl_list_empty(&next_col->views)) {
        struct swm_view *v = wl_container_of(next_col->views.next, v, link);
        l->focused = v;
        swm_layout_ensure_focused_visible(l);
    }
}

void swm_layout_move_column(struct swm_layout *l, int dir) {
    if (!l->focused || !l->focused->column || l->column_count < 2) {
        return;
    }
    struct swm_column *col = l->focused->column;
    if (dir > 0) {
        if (col->link.next == &l->columns) return;
        struct wl_list *after = col->link.next;
        wl_list_remove(&col->link);
        wl_list_insert(after, &col->link);
    } else if (dir < 0) {
        if (col->link.prev == &l->columns) return;
        struct wl_list *before = col->link.prev->prev;
        wl_list_remove(&col->link);
        wl_list_insert(before, &col->link);
    }
    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_cycle_width(struct swm_layout *l) {
    if (!l->focused || !l->focused->column) {
        return;
    }
    struct swm_column *col = l->focused->column;
    col->width_preset_idx = (col->width_preset_idx + 1) % NUM_WIDTH_PRESETS;
    col->width_proportion = WIDTH_PRESETS[col->width_preset_idx];
    swm_layout_recompute(l);
    swm_layout_ensure_focused_visible(l);
}

void swm_layout_scroll_delta(struct swm_layout *l, double dx) {
    double target = clamp_camera_target(l, l->camera.target + dx);
    l->last_scroll_ns = swm_now_ns();
    l->minimap_alpha = 1.0;
    swm_spring_set_target(&l->camera, swm_snap_px(target, l->scale));
}

struct swm_view *swm_layout_view_at(struct swm_layout *l, double screen_x, double screen_y,
                                    double *out_sx, double *out_sy) {
    double world_x = screen_x + l->camera.pos;
    double world_y = screen_y;

    struct swm_column *col;
    wl_list_for_each(col, &l->columns, link) {
        if (world_x < col->x || world_x > col->x + col->w) {
            continue;
        }
        struct swm_view *v;
        wl_list_for_each(v, &col->views, link) {
            if (world_y >= v->y && world_y <= v->y + v->h) {
                if (out_sx) *out_sx = world_x - v->x;
                if (out_sy) *out_sy = world_y - v->y;
                return v;
            }
        }
    }
    return NULL;
}

bool swm_layout_is_column_visible(const struct swm_layout *l, const struct swm_column *col) {
    double cam_l = l->camera.pos - 32.0;
    double cam_r = l->camera.pos + l->viewport_w + 32.0;
    return (col->x + col->w >= cam_l) && (col->x <= cam_r);
}

bool swm_layout_tick(struct swm_layout *l, double dt_sec, uint64_t now_ns, int *out_next_ms) {
    bool visual_change = swm_spring_step(&l->camera, dt_sec);
    int next_ms = visual_change ? 8 : 0;

    /* Fade ephemeral strip minimap 500ms after scroll settles without burning idle frames */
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
            /* Do NOT redraw during hold window; schedule a single wake-up when hold ends */
            int rem = (int)(500 - elapsed_ms);
            next_ms = rem > 1 ? rem : 1;
        }
    }

    if (out_next_ms) {
        *out_next_ms = next_ms;
    }
    return visual_change;
}
