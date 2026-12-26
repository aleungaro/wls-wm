#include "server.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

struct nested_backend {
    struct swm_backend base;

    struct wl_display *host_display;
    struct wl_registry *host_registry;
    struct wl_compositor *host_compositor;
    struct xdg_wm_base *host_wm_base;
    struct wl_seat *host_seat;
    struct wl_keyboard *host_keyboard;
    struct wl_pointer *host_pointer;

    struct wl_surface *host_surface;
    struct xdg_surface *host_xdg_surface;
    struct xdg_toplevel *host_toplevel;
    struct wl_callback *host_frame_cb;

    struct wl_event_source *host_event_src;

    int width;
    int height;
    int pending_w;
    int pending_h;
    bool configured;
    uint32_t mods;

    /* Batched host pointer axis frame state (wl_seat v5-v8) */
    uint32_t axis_source;
    bool axis_has_value[2];
    bool axis_stopped[2];
    double axis_value[2];
    int32_t axis_v120[2];
    uint32_t axis_time;
};

/* ---------- Unified Action Dispatcher & Hot Edges ---------- */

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
}

void swm_execute_action(struct swm_server *s, enum swm_action_type action, const char *arg) {
    if (s->session_lock_active &&
        action != SWM_ACT_OUTPUT_OFF &&
        action != SWM_ACT_OUTPUT_ON) {
        return;
    }
    switch (action) {
    case SWM_ACT_SPAWN:
        fprintf(stderr, "[wls-wm] spawn: %s\n", arg ? arg : "");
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
        if (swm_config_reload(&s->config)) {
            swm_config_resolve_mod(&s->config, s->backend && s->backend->is_drm);
            swm_layout_apply_config(&s->layout, &s->config);
            swm_seat_reload_xkb(s);
            if (s->backend && s->backend->ops->apply_input_config) {
                s->backend->ops->apply_input_config(s->backend);
            }
            swm_fractional_scale_notify_all(s);
            swm_output_broadcast_scale(s);
            swm_cursor_on_scale_change(s);
            swm_layer_arrange(s);
            swm_configure_all_views(s);
            s->overlay_dirty = true;
            swm_schedule_redraw(s);
        }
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
                    swm_configure_all_views(s);
                    swm_fractional_scale_notify_all(s);
                    swm_output_broadcast_scale(s);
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
    case SWM_ACT_QUIT:
        s->running = false;
        wl_display_terminate(s->display);
        break;
    case SWM_ACT_NONE:
    default:
        break;
    }
    swm_ipc_mark_dirty(s);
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

    /* Forward non-compositor keys to focused client */
    swm_seat_send_key(s, swm_now_ms(), key, state);
}

static enum swm_edge_zone detect_edge_zone(const struct swm_layout *l, double x, double y) {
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

static void update_hot_edge(struct swm_server *s, double x, double y) {
    if (!s->edge_timer || s->config.edge_bind_count == 0 || s->session_lock_active) {
        if (s->edge_timer && s->active_edge != SWM_EDGE_NONE) {
            s->active_edge = SWM_EDGE_NONE;
            s->edge_fired = false;
            wl_event_source_timer_update(s->edge_timer, 0);
        }
        return;
    }

    enum swm_edge_zone z = detect_edge_zone(&s->layout, x, y);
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

/* ---------- Host Keyboard Callbacks ---------- */

static void host_kbd_keymap(void *data, struct wl_keyboard *kbd,
                            uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)kbd; (void)format; (void)size;
    close(fd);
}

static void host_kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kbd; (void)serial; (void)surface; (void)keys;
}

static void host_kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
                           struct wl_surface *surface) {
    struct nested_backend *nb = data;
    nb->mods = 0;
    (void)kbd; (void)serial; (void)surface;
}

static void host_kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
                         uint32_t time, uint32_t key, uint32_t state) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)kbd; (void)serial; (void)time;

    xkb_keycode_t kc = key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(s->xkb_state, kc);

    bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    uint32_t bit = 0;
    if (sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R) bit = SWM_MOD_SUPER;
    else if (sym == XKB_KEY_Alt_L || sym == XKB_KEY_Alt_R) bit = SWM_MOD_ALT;
    else if (sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R) bit = SWM_MOD_SHIFT;
    else if (sym == XKB_KEY_Control_L || sym == XKB_KEY_Control_R) bit = SWM_MOD_CTRL;

    if (bit) {
        if (pressed) nb->mods |= bit;
        else nb->mods &= ~bit;
    }

    swm_handle_compositor_key(s, key, state, sym, nb->mods);
}

static void host_kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
                               uint32_t depressed, uint32_t latched,
                               uint32_t locked, uint32_t group) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)kbd; (void)serial;

    uint32_t prev_group = s->mods_group;
    s->mods_depressed = depressed;
    s->mods_latched = latched;
    s->mods_locked = locked;
    s->mods_group = group;
    if (group != prev_group) {
        swm_ipc_mark_dirty(s);
    }

    xkb_state_update_mask(s->xkb_state, depressed, latched, locked, 0, 0, group);

    uint32_t mods = 0;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_ALT;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_SUPER;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_SHIFT;
    if (xkb_state_mod_name_is_active(s->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0)
        mods |= SWM_MOD_CTRL;
    nb->mods = mods;

    swm_seat_send_modifiers(s);
}

static void host_kbd_repeat(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener host_kbd_listener = {
    .keymap = host_kbd_keymap,
    .enter = host_kbd_enter,
    .leave = host_kbd_leave,
    .key = host_kbd_key,
    .modifiers = host_kbd_modifiers,
    .repeat_info = host_kbd_repeat,
};

/* ---------- Host Pointer Callbacks ---------- */

static void host_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                           struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr; (void)serial; (void)surface;
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    double x = wl_fixed_to_double(sx) / sc;
    double y = wl_fixed_to_double(sy) / sc;
    update_hot_edge(s, x, y);
    swm_seat_pointer_motion(s, swm_now_ms(), x, y);
}

static void host_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                           struct wl_surface *surface) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr; (void)serial; (void)surface;
    s->active_edge = SWM_EDGE_NONE;
    s->edge_fired = false;
    if (s->edge_timer) {
        wl_event_source_timer_update(s->edge_timer, 0);
    }
}

static void host_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                            wl_fixed_t sx, wl_fixed_t sy) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr;
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    double x = wl_fixed_to_double(sx) / sc;
    double y = wl_fixed_to_double(sy) / sc;
    update_hot_edge(s, x, y);
    swm_seat_pointer_motion(s, time, x, y);
}

static void host_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                            uint32_t time, uint32_t button, uint32_t state) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr; (void)serial;
    if (s->show_hotkeys) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            s->show_hotkeys = false;
            swm_schedule_redraw(s);
        }
        return;
    }
    bool mod_held = s->config.mod_mask != 0 &&
                    ((nb->mods & s->config.mod_mask) == s->config.mod_mask);
    /* Mod+Left-Drag interactively repositions floating & sticky PiP windows */
    if (button == 0x110u /* BTN_LEFT */ &&
        state == WL_POINTER_BUTTON_STATE_PRESSED &&
        mod_held &&
        s->pointer_focus && s->pointer_focus->floating && !s->pointer_focus->fullscreen &&
        !s->layout.overview_active) {
        swm_layout_focus_view(&s->layout, s->pointer_focus);
        swm_seat_set_keyboard_focus(s, s->pointer_focus);
        s->drag_view = s->pointer_focus;
        s->drag_mode = SWM_DRAG_MOVE;
        s->drag_off_x = s->pointer_x - s->pointer_focus->x;
        s->drag_off_y = s->pointer_y - s->pointer_focus->y;
        return;
    }
    /* Mod+Right-Drag interactively resizes tiled columns (width) and floating windows (W x H) */
    if (button == 0x111u /* BTN_RIGHT */ &&
        state == WL_POINTER_BUTTON_STATE_PRESSED &&
        mod_held &&
        s->pointer_focus && !s->pointer_focus->fullscreen &&
        !s->layout.overview_active) {
        swm_layout_focus_view(&s->layout, s->pointer_focus);
        swm_seat_set_keyboard_focus(s, s->pointer_focus);
        s->drag_view = s->pointer_focus;
        s->drag_mode = SWM_DRAG_RESIZE;
        s->drag_start_x = s->pointer_x;
        s->drag_start_y = s->pointer_y;
        s->drag_start_w = s->pointer_focus->w;
        s->drag_start_h = s->pointer_focus->h;
        return;
    }
    swm_seat_pointer_button(s, time, button, state);
}

static void host_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                          uint32_t axis, wl_fixed_t value) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr;

    double val = wl_fixed_to_double(value);
    bool mod_held = s->config.mod_mask != 0 &&
                    ((nb->mods & s->config.mod_mask) == s->config.mod_mask);
    if (!s->session_lock_active &&
        (mod_held ||
         (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL &&
          (s->layout.overview_active || !s->pointer_focus)))) {
        /* Mod+Wheel or background/overview horizontal scroll pans the strip */
        swm_layout_scroll_delta(&s->layout, val * 6.0);
        swm_schedule_redraw(s);
        return;
    }
    if (axis <= 1u) {
        nb->axis_has_value[axis] = true;
        nb->axis_value[axis] = val;
        nb->axis_time = time;
    }
}

static void host_ptr_frame(void *data, struct wl_pointer *ptr) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;
    (void)ptr;
    for (uint32_t ax = 0; ax < 2u; ax++) {
        if (nb->axis_has_value[ax]) {
            swm_seat_pointer_axis_ex(s, nb->axis_time, ax, nb->axis_value[ax],
                                     nb->axis_source, nb->axis_v120[ax], false);
        } else if (nb->axis_stopped[ax]) {
            swm_seat_pointer_axis_ex(s, nb->axis_time, ax, 0.0,
                                     nb->axis_source, 0, true);
        }
        nb->axis_has_value[ax] = false;
        nb->axis_stopped[ax] = false;
        nb->axis_value[ax] = 0.0;
        nb->axis_v120[ax] = 0;
    }
    nb->axis_source = WL_POINTER_AXIS_SOURCE_WHEEL;
}

static void host_ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t src) {
    struct nested_backend *nb = data;
    (void)ptr;
    nb->axis_source = src;
}

static void host_ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis) {
    struct nested_backend *nb = data;
    (void)ptr;
    if (axis <= 1u) {
        nb->axis_stopped[axis] = true;
        nb->axis_time = time;
    }
}

static void host_ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t d) {
    struct nested_backend *nb = data;
    (void)ptr;
    if (axis <= 1u) {
        nb->axis_v120[axis] = d * 120;
    }
}

static void host_ptr_axis_value120(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t v120) {
    struct nested_backend *nb = data;
    (void)ptr;
    if (axis <= 1u) {
        nb->axis_v120[axis] = v120;
    }
}

static const struct wl_pointer_listener host_ptr_listener = {
    .enter = host_ptr_enter,
    .leave = host_ptr_leave,
    .motion = host_ptr_motion,
    .button = host_ptr_button,
    .axis = host_ptr_axis,
    .frame = host_ptr_frame,
    .axis_source = host_ptr_axis_source,
    .axis_stop = host_ptr_axis_stop,
    .axis_discrete = host_ptr_axis_discrete,
    .axis_value120 = host_ptr_axis_value120,
};

/* ---------- Host Seat / XDG / Registry ---------- */

static void host_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    struct nested_backend *nb = data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !nb->host_keyboard) {
        nb->host_keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(nb->host_keyboard, &host_kbd_listener, nb);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !nb->host_pointer) {
        nb->host_pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(nb->host_pointer, &host_ptr_listener, nb);
    }
}

static void host_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener host_seat_listener = {
    .capabilities = host_seat_caps,
    .name = host_seat_name,
};

static void host_wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener host_wm_base_listener = {
    .ping = host_wm_base_ping,
};

static void host_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    struct nested_backend *nb = data;
    struct swm_server *s = nb->base.server;

    xdg_surface_ack_configure(xs, serial);
    nb->configured = true;

    if (nb->pending_w > 0 && nb->pending_h > 0 &&
        (nb->pending_w != nb->width || nb->pending_h != nb->height)) {
        nb->width = nb->pending_w;
        nb->height = nb->pending_h;
        double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
        swm_layout_resize_viewport(&s->layout, (double)nb->width / sc, (double)nb->height / sc, sc);
        swm_layer_arrange(s);
        swm_configure_all_views(s);
        if (s->vk) {
            swm_vk_resize(s->vk, (uint32_t)nb->width, (uint32_t)nb->height);
        }
        swm_schedule_redraw(s);
    }
}

static const struct xdg_surface_listener host_xdg_surface_listener = {
    .configure = host_xdg_surface_configure,
};

static void host_toplevel_configure(void *data, struct xdg_toplevel *top,
                                    int32_t w, int32_t h, struct wl_array *states) {
    struct nested_backend *nb = data;
    (void)top; (void)states;
    if (w > 0 && h > 0) {
        nb->pending_w = w;
        nb->pending_h = h;
    }
}

static void host_toplevel_close(void *data, struct xdg_toplevel *top) {
    struct nested_backend *nb = data;
    (void)top;
    nb->base.server->running = false;
    wl_display_terminate(nb->base.server->display);
}

static const struct xdg_toplevel_listener host_toplevel_listener = {
    .configure = host_toplevel_configure,
    .close = host_toplevel_close,
};

static void host_registry_global(void *data, struct wl_registry *reg,
                                 uint32_t name, const char *iface, uint32_t ver) {
    struct nested_backend *nb = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        nb->host_compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        nb->host_wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 2 ? ver : 2);
        xdg_wm_base_add_listener(nb->host_wm_base, &host_wm_base_listener, nb);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        nb->host_seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 8 ? ver : 8);
        wl_seat_add_listener(nb->host_seat, &host_seat_listener, nb);
    }
}

static void host_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener host_registry_listener = {
    .global = host_registry_global,
    .global_remove = host_registry_remove,
};

/* ---------- Event Loop Integration ---------- */

static int on_host_display_event(int fd, uint32_t mask, void *data) {
    struct nested_backend *nb = data;
    (void)fd;

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        nb->base.server->running = false;
        wl_display_terminate(nb->base.server->display);
        return 0;
    }

    if (mask & WL_EVENT_READABLE) {
        if (wl_display_dispatch(nb->host_display) < 0) {
            nb->base.server->running = false;
            wl_display_terminate(nb->base.server->display);
            return 0;
        }
    }
    wl_display_flush(nb->host_display);
    return 0;
}

static void *nested_get_wl_display(struct swm_backend *b) {
    struct nested_backend *nb = (struct nested_backend *)b;
    return nb->host_display;
}

static void *nested_get_wl_surface(struct swm_backend *b) {
    struct nested_backend *nb = (struct nested_backend *)b;
    return nb->host_surface;
}

static void nested_get_size(struct swm_backend *b, int *out_w, int *out_h) {
    struct nested_backend *nb = (struct nested_backend *)b;
    if (out_w) *out_w = nb->width;
    if (out_h) *out_h = nb->height;
}

static const char *nested_get_output_name(struct swm_backend *b) {
    (void)b;
    return "nested";
}

static void on_host_frame_cb(void *data, struct wl_callback *cb, uint32_t time) {
    struct nested_backend *nb = data;
    (void)time;
    wl_callback_destroy(cb);
    if (nb->host_frame_cb == cb) {
        nb->host_frame_cb = NULL;
    }
    swm_on_host_frame_done(nb->base.server);
}

static const struct wl_callback_listener host_frame_listener = {
    .done = on_host_frame_cb,
};

static void nested_prepare_frame(struct swm_backend *b) {
    struct nested_backend *nb = (struct nested_backend *)b;
    /* Must attach wl_surface_frame BEFORE vkQueuePresentKHR commits host_surface */
    if (!nb->host_frame_cb && nb->host_surface) {
        nb->host_frame_cb = wl_surface_frame(nb->host_surface);
        wl_callback_add_listener(nb->host_frame_cb, &host_frame_listener, nb);
        nb->base.server->host_frame_pending = true;
    }
}

static void nested_request_frame(struct swm_backend *b) {
    struct nested_backend *nb = (struct nested_backend *)b;
    wl_display_flush(nb->host_display);
}

static void nested_destroy(struct swm_backend *b) {
    struct nested_backend *nb = (struct nested_backend *)b;
    if (nb->host_frame_cb) wl_callback_destroy(nb->host_frame_cb);
    if (nb->host_event_src) wl_event_source_remove(nb->host_event_src);
    if (nb->host_toplevel) xdg_toplevel_destroy(nb->host_toplevel);
    if (nb->host_xdg_surface) xdg_surface_destroy(nb->host_xdg_surface);
    if (nb->host_surface) wl_surface_destroy(nb->host_surface);
    if (nb->host_pointer) wl_pointer_destroy(nb->host_pointer);
    if (nb->host_keyboard) wl_keyboard_destroy(nb->host_keyboard);
    if (nb->host_seat) wl_seat_destroy(nb->host_seat);
    if (nb->host_wm_base) xdg_wm_base_destroy(nb->host_wm_base);
    if (nb->host_compositor) wl_compositor_destroy(nb->host_compositor);
    if (nb->host_registry) wl_registry_destroy(nb->host_registry);
    if (nb->host_display) wl_display_disconnect(nb->host_display);
    free(nb);
}

static const struct swm_backend_ops nested_ops = {
    .destroy = nested_destroy,
    .get_wl_display = nested_get_wl_display,
    .get_wl_surface = nested_get_wl_surface,
    .get_size = nested_get_size,
    .prepare_frame = nested_prepare_frame,
    .request_frame = nested_request_frame,
    .get_output_name = nested_get_output_name,
};

struct swm_backend *swm_backend_nested_create(struct swm_server *s, int width, int height) {
    struct nested_backend *nb = calloc(1, sizeof(*nb));
    if (!nb) return NULL;

    nb->base.ops = &nested_ops;
    nb->base.server = s;
    nb->width = width;
    nb->height = height;

    nb->host_display = wl_display_connect(NULL);
    if (!nb->host_display) {
        fprintf(stderr, "[wls-wm] failed to connect to host Wayland display (is WAYLAND_DISPLAY set?)\n");
        free(nb);
        return NULL;
    }

    nb->host_registry = wl_display_get_registry(nb->host_display);
    wl_registry_add_listener(nb->host_registry, &host_registry_listener, nb);
    wl_display_roundtrip(nb->host_display);

    if (!nb->host_compositor || !nb->host_wm_base) {
        fprintf(stderr, "[wls-wm] host compositor missing wl_compositor or xdg_wm_base\n");
        nested_destroy(&nb->base);
        return NULL;
    }

    nb->host_surface = wl_compositor_create_surface(nb->host_compositor);
    nb->host_xdg_surface = xdg_wm_base_get_xdg_surface(nb->host_wm_base, nb->host_surface);
    xdg_surface_add_listener(nb->host_xdg_surface, &host_xdg_surface_listener, nb);

    nb->host_toplevel = xdg_surface_get_toplevel(nb->host_xdg_surface);
    xdg_toplevel_add_listener(nb->host_toplevel, &host_toplevel_listener, nb);
    xdg_toplevel_set_title(nb->host_toplevel, "wls-wm (Vulkan nested)");
    xdg_toplevel_set_app_id(nb->host_toplevel, "wls-wm");

    wl_surface_commit(nb->host_surface);
    wl_display_roundtrip(nb->host_display);

    int host_fd = wl_display_get_fd(nb->host_display);
    nb->host_event_src = wl_event_loop_add_fd(s->loop, host_fd, WL_EVENT_READABLE,
                                              on_host_display_event, nb);
    return &nb->base;
}
