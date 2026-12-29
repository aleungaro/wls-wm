#include "server.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wayland-server-protocol.h>

/* ---------- Multi-Output Focus & Workspace Sync Helpers ---------- */

static void sync_active_output_workspace(struct swm_server *s) {
    if (!s || !s->layout.active_ws || s->output_head_count <= 0) return;
    int idx = s->active_output_idx;
    if (idx < 0 || idx >= s->output_head_count || !s->output_heads[idx].enabled) {
        idx = -1;
        for (int i = 0; i < s->output_head_count; i++) {
            if (s->output_heads[i].enabled) {
                idx = i;
                break;
            }
        }
        if (idx < 0) return;
        s->active_output_idx = idx;
    }
    for (int i = 0; i < s->output_head_count; i++) {
        s->output_heads[i].focused = (i == idx);
    }
    s->output_heads[idx].active_workspace = s->layout.active_ws->index;
}

static int find_target_output_head(const struct swm_server *s, const char *arg) {
    if (!s || s->output_head_count <= 0) return -1;
    int enabled[SWM_MAX_OUTPUT_HEADS];
    int en_cnt = 0;
    int cur_pos = -1;
    for (int i = 0; i < s->output_head_count; i++) {
        if (!s->output_heads[i].enabled) continue;
        if (i == s->active_output_idx) cur_pos = en_cnt;
        enabled[en_cnt++] = i;
    }
    if (en_cnt == 0) return -1;
    if (!arg || arg[0] == '\0' || strcasecmp(arg, "next") == 0) {
        if (en_cnt == 1) return enabled[0];
        return enabled[(cur_pos >= 0 ? (cur_pos + 1) : 0) % en_cnt];
    }
    if (strcasecmp(arg, "prev") == 0) {
        if (en_cnt == 1) return enabled[0];
        return enabled[(cur_pos >= 0 ? (cur_pos + en_cnt - 1) : 0) % en_cnt];
    }
    for (int i = 0; i < en_cnt; i++) {
        if (strcmp(s->output_heads[enabled[i]].name, arg) == 0) {
            return enabled[i];
        }
    }
    return -1;
}

static bool focus_output_head(struct swm_server *s, int target_idx) {
    if (!s || target_idx < 0 || target_idx >= s->output_head_count) return false;
    if (!s->output_heads[target_idx].enabled) return false;

    /* Save outgoing output's current active workspace */
    sync_active_output_workspace(s);

    s->active_output_idx = target_idx;
    for (int i = 0; i < s->output_head_count; i++) {
        s->output_heads[i].focused = (i == target_idx);
    }

    int target_ws = s->output_heads[target_idx].active_workspace;
    if (target_ws < 0) target_ws = 0;
    (void)swm_layout_focus_workspace(&s->layout, target_ws);
    if (s->layout.active_ws) {
        s->output_heads[target_idx].active_workspace = s->layout.active_ws->index;
    }
    swm_popups_dismiss_all(s);
    swm_configure_all_views(s);
    swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
    return true;
}

/* ---------- Unified View Configure & Action Dispatcher ---------- */

void swm_configure_all_views(struct swm_server *s) {
    struct swm_workspace *ws;
    wl_list_for_each(ws, &s->layout.workspaces, link) {
        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                swm_view_configure(v);
            }
        }
    }
    struct swm_view *fv;
    wl_list_for_each(fv, &s->layout.floating_views, link) {
        swm_view_configure(fv);
    }
    swm_idle_sync_inhibitors(s);
}

void swm_execute_action(struct swm_server *s, enum swm_action_type action, const char *arg) {
    if (s->session_lock_active &&
        action != SWM_ACT_OUTPUT_OFF &&
        action != SWM_ACT_OUTPUT_ON) {
        return;
    }
    switch (action) {
    case SWM_ACT_SPAWN:
        swm_log(SWM_LOG_DEBUG, "wls-wm", "spawn: %s", arg ? arg : "");
        if (s->layout.overview_active) {
            swm_layout_set_overview(&s->layout, false);
        }
        swm_spawn_cmd(s, arg);
        break;
    case SWM_ACT_FOCUS_LEFT:
        swm_layout_focus_dir(&s->layout, -1);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_FOCUS_RIGHT:
        swm_layout_focus_dir(&s->layout, 1);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_FOCUS_UP:
        swm_layout_focus_vert(&s->layout, -1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_FOCUS_DOWN:
        swm_layout_focus_vert(&s->layout, 1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_WORKSPACE_UP:
        swm_popups_dismiss_all(s);
        swm_layout_switch_workspace(&s->layout, -1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_WORKSPACE_DOWN:
        swm_popups_dismiss_all(s);
        swm_layout_switch_workspace(&s->layout, 1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_FOCUS_WORKSPACE:
        if (arg) {
            char *end = NULL;
            long idx = strtol(arg, &end, 10);
            if (end != arg && *end == '\0' && idx >= 0 && idx <= 64) {
                swm_popups_dismiss_all(s);
                if (swm_layout_focus_workspace(&s->layout, (int)idx)) {
                    swm_configure_all_views(s);
                    swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
                    swm_schedule_redraw(s);
                }
            }
        }
        break;
    case SWM_ACT_FOCUS_COLUMN:
        if (arg) {
            char *end = NULL;
            long idx = strtol(arg, &end, 10);
            if (end != arg && *end == '\0' && idx >= 0 && idx <= 256) {
                if (swm_layout_focus_column(&s->layout, (int)idx)) {
                    swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
                    swm_schedule_redraw(s);
                }
            }
        }
        break;
    case SWM_ACT_MOVE_LEFT:
        swm_layout_move_column(&s->layout, -1);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_MOVE_RIGHT:
        swm_layout_move_column(&s->layout, 1);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_MOVE_WS_UP:
        swm_layout_move_to_workspace(&s->layout, -1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_MOVE_WS_DOWN:
        swm_layout_move_to_workspace(&s->layout, 1);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_MOVE_TO_WORKSPACE:
        if (arg) {
            char *end = NULL;
            long idx = strtol(arg, &end, 10);
            if (end != arg && *end == '\0' && idx >= 0 && idx <= 16) {
                swm_popups_dismiss_all(s);
                if (swm_layout_move_to_workspace_index(&s->layout, (int)idx)) {
                    swm_configure_all_views(s);
                    swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
                    swm_schedule_redraw(s);
                }
            }
        }
        break;
    case SWM_ACT_CONSUME_WINDOW:
        swm_layout_consume_window(&s->layout);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_EXPEL_WINDOW:
        swm_layout_expel_window(&s->layout);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_CYCLE_WIDTH:
        swm_layout_cycle_width(&s->layout);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_MAXIMIZE_COLUMN:
        swm_layout_maximize_column(&s->layout);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_TOGGLE_FULLSCREEN:
        swm_layout_toggle_fullscreen(&s->layout);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_RESIZE_GROW:
        swm_layout_resize_focused(&s->layout, 80.0, 60.0);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_RESIZE_SHRINK:
        swm_layout_resize_focused(&s->layout, -80.0, -60.0);
        swm_configure_all_views(s);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_CENTER_COLUMN:
        swm_layout_center_column(&s->layout);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_TOGGLE_FLOATING:
        swm_layout_toggle_floating(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_TOGGLE_STICKY:
        swm_layout_toggle_sticky(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_TOGGLE_SCRATCHPAD:
        swm_layout_toggle_scratchpad(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_SCRATCHPAD_ADD:
        swm_layout_scratchpad_add(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_SCRATCHPAD_NEXT:
        swm_layout_scratchpad_next(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_UNSCRATCHPAD:
        swm_layout_unscratchpad(&s->layout);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_FOCUS_PREVIOUS: {
        struct swm_view *target = s->prev_keyboard_focus;
        if (target && target != s->keyboard_focus && target->mapped &&
            (target->column || target->floating)) {
            if (s->layout.overview_active) {
                swm_layout_set_overview(&s->layout, false);
            }
            if (target->scratchpad_hidden) {
                target->scratchpad_hidden = false;
            }
            swm_layout_focus_view(&s->layout, target);
            swm_configure_all_views(s);
            swm_seat_set_keyboard_focus(s, target);
            swm_schedule_redraw(s);
        }
        break;
    }
    case SWM_ACT_SWITCH_KB_LAYOUT:
        swm_seat_switch_kb_layout(s);
        break;
    case SWM_ACT_TOGGLE_OVERVIEW:
        swm_popups_dismiss_all(s);
        s->drag_view = NULL;
        s->drag_mode = SWM_DRAG_NONE;
        swm_layout_toggle_overview(&s->layout);
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_CLOSE: {
        swm_popups_dismiss_all(s);
        struct swm_view *foc = swm_layout_focused_view(&s->layout);
        if (foc) swm_view_close(foc);
        break;
    }
    case SWM_ACT_SHOW_HOTKEYS:
        if (s->overlay_dirty) {
            swm_overlay_rebuild(s);
        }
        s->show_hotkeys = true;
        swm_schedule_redraw(s);
        break;
    case SWM_ACT_RELOAD_CONFIG:
        swm_reload_config_atomic(s);
        break;
    case SWM_ACT_OUTPUT_OFF:
        if (s->backend && s->backend->ops->set_output_power) {
            s->backend->ops->set_output_power(s->backend, false);
        }
        break;
    case SWM_ACT_OUTPUT_ON:
        if (s->backend && s->backend->ops->set_output_power) {
            s->backend->ops->set_output_power(s->backend, true);
        }
        break;
    case SWM_ACT_OUTPUT_SCALE:
        if (arg) {
            char *end = NULL;
            double sc = strtod(arg, &end);
            if (end != arg && *end == '\0' && isfinite(sc) && sc > 0.0) {
                if (sc < 0.5) sc = 0.5;
                if (sc > 4.0) sc = 4.0;
                int phys_w = 0, phys_h = 0;
                if (s->backend && s->backend->ops && s->backend->ops->get_size) {
                    s->backend->ops->get_size(s->backend, &phys_w, &phys_h);
                }
                if (phys_w <= 0 || phys_h <= 0) {
                    double old_sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
                    phys_w = (int)llround(s->layout.viewport_w * old_sc);
                    phys_h = (int)llround(s->layout.viewport_h * old_sc);
                }
                if (phys_w > 0 && phys_h > 0) {
                    s->config.output_scale = sc;
                    if (s->backend && s->backend->ops && s->backend->ops->get_output_name) {
                        swm_output_scale_remember(s, s->backend->ops->get_output_name(s->backend), sc);
                    }
                    swm_layout_resize_viewport(&s->layout,
                                               (double)phys_w / sc,
                                               (double)phys_h / sc, sc);
                    swm_layer_arrange(s);
                    swm_lock_surface_reconfigure(s);
                    swm_configure_all_views(s);
                    swm_fractional_scale_notify_all(s);
                    swm_output_broadcast_scale(s);
                    swm_xdg_output_notify_all(s);
                    swm_cursor_on_scale_change(s);
                    swm_schedule_redraw(s);
                }
            }
        }
        break;
    case SWM_ACT_SWITCH_OUTPUT:
        if (s->backend && s->backend->ops && s->backend->ops->switch_output) {
            s->backend->ops->switch_output(s->backend, arg);
        }
        break;
    case SWM_ACT_FOCUS_OUTPUT: {
        int tidx = find_target_output_head(s, arg);
        if (tidx >= 0) {
            focus_output_head(s, tidx);
        }
        break;
    }
    case SWM_ACT_MOVE_TO_OUTPUT: {
        int tidx = find_target_output_head(s, arg);
        if (tidx >= 0 && tidx != s->active_output_idx) {
            int target_ws = s->output_heads[tidx].active_workspace;
            if (target_ws < 0) target_ws = 0;
            if (swm_layout_move_to_workspace_index(&s->layout, target_ws)) {
                focus_output_head(s, tidx);
            }
        }
        break;
    }
    case SWM_ACT_QUIT:
        s->running = false;
        wl_display_terminate(s->display);
        break;
    case SWM_ACT_NONE:
    default:
        break;
    }
    sync_active_output_workspace(s);
    swm_ipc_mark_dirty(s);
}

bool swm_reload_config_atomic(struct swm_server *s) {
    if (!s) return false;

    int live_hz = s->config.output_hz;
    bool is_drm = (s->backend && s->backend->is_drm);

    struct swm_config candidate;
    memset(&candidate, 0, sizeof(candidate));
    bool loaded = false;
    if (s->config.path && s->config.path[0] != '\0') {
        loaded = swm_config_load_file(&candidate, s->config.path);
    } else {
        loaded = swm_config_load_auto(&candidate, NULL);
    }
    if (!loaded) {
        swm_config_free(&candidate);
        swm_log(SWM_LOG_WARN, "config", "atomic reload aborted; keeping previous active config");
        return false;
    }

    /* Validate XKB keymap BEFORE committing the new configuration */
    if (!swm_config_validate_xkb(&candidate)) {
        swm_log(SWM_LOG_ERROR, "config",
                "atomic reload aborted: invalid XKB config (layout='%s' variant='%s' options='%s'); "
                "keeping previous active config",
                candidate.xkb_layout ? candidate.xkb_layout : "",
                candidate.xkb_variant ? candidate.xkb_variant : "",
                candidate.xkb_options ? candidate.xkb_options : "");
        swm_config_free(&candidate);
        return false;
    }

    /* Preserve live DRM/KMS mode refresh rate across config reload */
    if (live_hz > 0 && (is_drm || live_hz != 60)) {
        candidate.output_hz = live_hz;
    }

    swm_config_resolve_mod(&candidate, is_drm);
    swm_config_free(&s->config);
    s->config = candidate;

    swm_layout_apply_config(&s->layout, &s->config);
    swm_seat_reload_xkb(s);
    if (s->backend && s->backend->ops && s->backend->ops->apply_input_config) {
        s->backend->ops->apply_input_config(s->backend);
    }
    swm_fractional_scale_notify_all(s);
    swm_output_broadcast_scale(s);
    swm_xdg_output_notify_all(s);
    swm_cursor_on_scale_change(s);
    swm_layer_arrange(s);
    swm_lock_surface_reconfigure(s);
    swm_configure_all_views(s);
    s->overlay_dirty = true;
    swm_ipc_mark_dirty(s);
    swm_schedule_redraw(s);
    return true;
}

static bool is_modifier_sym(xkb_keysym_t sym) {
    switch (sym) {
    case XKB_KEY_Shift_L:   case XKB_KEY_Shift_R:
    case XKB_KEY_Control_L: case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L:     case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L:   case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:    case XKB_KEY_Meta_R:
    case XKB_KEY_ISO_Level3_Shift:
    case XKB_KEY_Caps_Lock:
        return true;
    default:
        return false;
    }
}

void swm_handle_compositor_key(struct swm_server *s, uint32_t key, uint32_t state,
                               xkb_keysym_t sym, uint32_t mods) {
    swm_idle_notify_activity(s);
    if (s->session_lock_active) {
        /* While locked, block all compositor shortcuts and forward keys only to lock surface */
        swm_seat_send_key(s, swm_now_ms(), key, state);
        return;
    }
    bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);

    /* If hotkey overlay is open, close on ANY non-modifier keypress without leaking it */
    if (s->show_hotkeys) {
        if (pressed && !is_modifier_sym(sym)) {
            s->show_hotkeys = false;
            swm_schedule_redraw(s);
        }
        return;
    }

    if (pressed) {
        const struct swm_keybind *b = swm_config_match_bind(&s->config, mods, sym);
        if (b) {
            swm_execute_action(s, b->action, b->arg);
            return;
        }

        /* Scale Windows Overview keyboard navigation (no modifier required) */
        if (s->layout.overview_active) {
            xkb_keysym_t low = xkb_keysym_to_lower(sym);
            if (low == XKB_KEY_Escape || low == XKB_KEY_Return ||
                low == XKB_KEY_q || low == XKB_KEY_space) {
                swm_layout_set_overview(&s->layout, false);
                swm_schedule_redraw(s);
            } else if (low == XKB_KEY_h || low == XKB_KEY_Left) {
                swm_execute_action(s, SWM_ACT_FOCUS_LEFT, NULL);
            } else if (low == XKB_KEY_l || low == XKB_KEY_Right) {
                swm_execute_action(s, SWM_ACT_FOCUS_RIGHT, NULL);
            } else if (low == XKB_KEY_k || low == XKB_KEY_Up) {
                swm_execute_action(s, SWM_ACT_FOCUS_UP, NULL);
            } else if (low == XKB_KEY_j || low == XKB_KEY_Down) {
                swm_execute_action(s, SWM_ACT_FOCUS_DOWN, NULL);
            }
            return;
        }
    }

    if (s->layout.overview_active) {
        return; /* Swallow key releases in Overview mode */
    }

    /* Forward non-compositor keys to focused client (or active input-method keyboard grab) */
    swm_seat_send_key(s, swm_now_ms(), key, state);
}

/* ---------- Shared Hot-Edge & Mod-Drag Input Helpers ---------- */

enum swm_edge_zone swm_detect_edge_zone(const struct swm_layout *l, double x, double y) {
    const double edge = 6.0;
    const double corner = 24.0;
    double w = l->viewport_w;
    double h = l->viewport_h;

    bool at_l = x <= edge;
    bool at_r = x >= w - edge;
    bool at_t = y <= edge;
    bool at_b = y >= h - edge;

    if ((at_l && y <= corner) || (at_t && x <= corner)) return SWM_EDGE_TOP_LEFT;
    if ((at_r && y <= corner) || (at_t && x >= w - corner)) return SWM_EDGE_TOP_RIGHT;
    if ((at_l && y >= h - corner) || (at_b && x <= corner)) return SWM_EDGE_BOTTOM_LEFT;
    if ((at_r && y >= h - corner) || (at_b && x >= w - corner)) return SWM_EDGE_BOTTOM_RIGHT;
    if (at_l) return SWM_EDGE_LEFT;
    if (at_r) return SWM_EDGE_RIGHT;
    if (at_t) return SWM_EDGE_TOP;
    if (at_b) return SWM_EDGE_BOTTOM;
    return SWM_EDGE_NONE;
}

void swm_hot_edge_update(struct swm_server *s, double x, double y) {
    if (!s->edge_timer || s->config.edge_bind_count == 0 || s->session_lock_active) {
        if (s->edge_timer && s->active_edge != SWM_EDGE_NONE) {
            s->active_edge = SWM_EDGE_NONE;
            s->edge_fired = false;
            wl_event_source_timer_update(s->edge_timer, 0);
        }
        return;
    }

    enum swm_edge_zone z = swm_detect_edge_zone(&s->layout, x, y);
    if (z == s->active_edge) {
        return;
    }
    s->active_edge = z;
    s->edge_fired = false;

    if (z != SWM_EDGE_NONE && swm_config_match_edge(&s->config, z) != NULL) {
        int dwell = s->config.edge_dwell_ms > 0 ? s->config.edge_dwell_ms : 220;
        wl_event_source_timer_update(s->edge_timer, dwell);
    } else {
        wl_event_source_timer_update(s->edge_timer, 0);
    }
}

bool swm_handle_mod_button(struct swm_server *s, uint32_t button, uint32_t state, uint32_t mods) {
    if (!s) return false;
    if (s->show_hotkeys) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            s->show_hotkeys = false;
            swm_schedule_redraw(s);
        }
        return true;
    }

    bool mod_held = s->config.mod_mask != 0 &&
                    ((mods & s->config.mod_mask) == s->config.mod_mask);
    if (!mod_held || state != WL_POINTER_BUTTON_STATE_PRESSED ||
        !s->pointer_focus || s->pointer_focus->fullscreen || s->layout.overview_active) {
        return false;
    }

    /* Mod+Left-Drag interactively repositions floating & sticky PiP windows */
    if (button == 0x110u /* BTN_LEFT */ && s->pointer_focus->floating) {
        swm_layout_focus_view(&s->layout, s->pointer_focus);
        swm_seat_set_keyboard_focus(s, s->pointer_focus);
        s->drag_view = s->pointer_focus;
        s->drag_mode = SWM_DRAG_MOVE;
        s->drag_edges = 0;
        s->drag_off_x = s->pointer_x - s->pointer_focus->x;
        s->drag_off_y = s->pointer_y - s->pointer_focus->y;
        return true;
    }

    /* Mod+Right-Drag interactively resizes tiled columns (width) and floating windows (W x H) */
    if (button == 0x111u /* BTN_RIGHT */) {
        swm_layout_focus_view(&s->layout, s->pointer_focus);
        swm_seat_set_keyboard_focus(s, s->pointer_focus);
        s->drag_view = s->pointer_focus;
        s->drag_mode = SWM_DRAG_RESIZE;
        s->drag_edges = 0xAu; /* bottom-right */
        s->drag_start_x = s->pointer_x;
        s->drag_start_y = s->pointer_y;
        s->drag_start_view_x = s->pointer_focus->x;
        s->drag_start_view_y = s->pointer_focus->y;
        s->drag_start_w = s->pointer_focus->w;
        s->drag_start_h = s->pointer_focus->h;
        return true;
    }

    return false;
}
