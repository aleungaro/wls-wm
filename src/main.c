#include "server.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool on_ipc_action(struct swm_server *s, const char *act, const char *arg) {
    if (strcmp(act, "focus-workspace") == 0) {
        if (s->session_lock_active || !arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 64) return false;
        if (!swm_layout_focus_workspace(&s->layout, (int)idx)) return false;
        swm_popups_dismiss_all(s);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        return true;
    }
    if (strcmp(act, "focus-window") == 0) {
        if (s->session_lock_active || !arg) return false;
        char *end = NULL;
        unsigned long id = strtoul(arg, &end, 10);
        if (end == arg || *end != '\0' || id == 0 || id > UINT32_MAX) return false;
        struct swm_view *target = swm_layout_find_view_by_id(&s->layout, (uint32_t)id);
        if (!target) return false;
        if (s->layout.overview_active) {
            swm_layout_set_overview(&s->layout, false);
        }
        if (target->scratchpad_hidden) {
            target->scratchpad_hidden = false;
        }
        swm_layout_focus_view(&s->layout, target);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, target);
        swm_ipc_mark_dirty(s);
        swm_schedule_redraw(s);
        return true;
    }
    if (strcmp(act, "focus-column") == 0) {
        if (s->session_lock_active || !arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 256) return false;
        if (!swm_layout_focus_column(&s->layout, (int)idx)) return false;
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        return true;
    }
    if (strcmp(act, "move-to-workspace") == 0) {
        if (s->session_lock_active || !arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 16) return false;
        if (!swm_layout_move_to_workspace_index(&s->layout, (int)idx)) return false;
        swm_popups_dismiss_all(s);
        swm_configure_all_views(s);
        swm_seat_set_keyboard_focus(s, swm_layout_focused_view(&s->layout));
        swm_schedule_redraw(s);
        return true;
    }
    if (strcmp(act, "output-scale") == 0) {
        if (s->session_lock_active || !arg) return false;
        char *end = NULL;
        double sc = strtod(arg, &end);
        if (end == arg || *end != '\0' || !isfinite(sc) || sc <= 0.0) return false;
        swm_execute_action(s, SWM_ACT_OUTPUT_SCALE, arg);
        return true;
    }
    if (strcmp(act, "switch-output") == 0) {
        if (s->session_lock_active) return false;
        if (!s->backend || !s->backend->ops || !s->backend->ops->switch_output) return false;
        return s->backend->ops->switch_output(s->backend, arg);
    }

    enum swm_action_type type = SWM_ACT_NONE;
    if (strcmp(act, "focus-left") == 0)                 type = SWM_ACT_FOCUS_LEFT;
    else if (strcmp(act, "focus-right") == 0)           type = SWM_ACT_FOCUS_RIGHT;
    else if (strcmp(act, "focus-up") == 0)              type = SWM_ACT_FOCUS_UP;
    else if (strcmp(act, "focus-down") == 0)            type = SWM_ACT_FOCUS_DOWN;
    else if (strcmp(act, "workspace-up") == 0)          type = SWM_ACT_WORKSPACE_UP;
    else if (strcmp(act, "workspace-down") == 0)        type = SWM_ACT_WORKSPACE_DOWN;
    else if (strcmp(act, "move-left") == 0)             type = SWM_ACT_MOVE_LEFT;
    else if (strcmp(act, "move-right") == 0)            type = SWM_ACT_MOVE_RIGHT;
    else if (strcmp(act, "move-workspace-up") == 0)     type = SWM_ACT_MOVE_WS_UP;
    else if (strcmp(act, "move-workspace-down") == 0)   type = SWM_ACT_MOVE_WS_DOWN;
    else if (strcmp(act, "consume-window") == 0)        type = SWM_ACT_CONSUME_WINDOW;
    else if (strcmp(act, "expel-window") == 0)          type = SWM_ACT_EXPEL_WINDOW;
    else if (strcmp(act, "cycle-width") == 0)           type = SWM_ACT_CYCLE_WIDTH;
    else if (strcmp(act, "maximize-column") == 0 ||
             strcmp(act, "toggle-maximize") == 0)       type = SWM_ACT_MAXIMIZE_COLUMN;
    else if (strcmp(act, "toggle-fullscreen") == 0 ||
             strcmp(act, "fullscreen") == 0)            type = SWM_ACT_TOGGLE_FULLSCREEN;
    else if (strcmp(act, "resize-grow") == 0)           type = SWM_ACT_RESIZE_GROW;
    else if (strcmp(act, "resize-shrink") == 0)         type = SWM_ACT_RESIZE_SHRINK;
    else if (strcmp(act, "center-column") == 0)         type = SWM_ACT_CENTER_COLUMN;
    else if (strcmp(act, "toggle-floating") == 0)       type = SWM_ACT_TOGGLE_FLOATING;
    else if (strcmp(act, "toggle-sticky") == 0)         type = SWM_ACT_TOGGLE_STICKY;
    else if (strcmp(act, "toggle-scratchpad") == 0)     type = SWM_ACT_TOGGLE_SCRATCHPAD;
    else if (strcmp(act, "toggle-overview") == 0)       type = SWM_ACT_TOGGLE_OVERVIEW;
    else if (strcmp(act, "focus-previous") == 0)        type = SWM_ACT_FOCUS_PREVIOUS;
    else if (strcmp(act, "switch-kb-layout") == 0)      type = SWM_ACT_SWITCH_KB_LAYOUT;
    else if (strcmp(act, "close") == 0)                 type = SWM_ACT_CLOSE;
    else if (strcmp(act, "show-hotkeys") == 0)          type = SWM_ACT_SHOW_HOTKEYS;
    else if (strcmp(act, "reload-config") == 0)         type = SWM_ACT_RELOAD_CONFIG;
    else if (strcmp(act, "output-off") == 0)            type = SWM_ACT_OUTPUT_OFF;
    else if (strcmp(act, "output-on") == 0)             type = SWM_ACT_OUTPUT_ON;
    else if (strcmp(act, "quit") == 0)                  type = SWM_ACT_QUIT;
    else return false; /* Raw shell 'spawn' is intentionally disallowed over IPC */

    if (s->session_lock_active &&
        type != SWM_ACT_OUTPUT_OFF && type != SWM_ACT_OUTPUT_ON) {
        return false;
    }
    swm_execute_action(s, type, NULL);
    return true;
}

static int on_edge_timer(void *data) {
    struct swm_server *s = data;
    if (!s->running || s->session_lock_active || s->show_hotkeys ||
        s->active_edge == SWM_EDGE_NONE || s->edge_fired) {
        return 0;
    }
    const struct swm_edge_bind *eb = swm_config_match_edge(&s->config, s->active_edge);
    if (eb) {
        s->edge_fired = true;
        swm_execute_action(s, eb->action, eb->arg);
    }
    return 0;
}

static int on_signal(int sig, void *data) {
    struct swm_server *s = data;
    (void)sig;
    s->running = false;
    wl_display_terminate(s->display);
    return 0;
}

static void deliver_frame_done_callbacks(struct swm_server *s, uint64_t now) {
    uint32_t now_ms = (uint32_t)(now / 1000000ULL);
    struct swm_surface *surf;
    wl_list_for_each(surf, &s->surfaces, link) {
        /* Walk subsurface hierarchy to root surface for visibility throttling (GP5) */
        const struct swm_surface *root = surf;
        for (int depth = 0; root->parent && depth < 16; depth++) {
            root = root->parent;
        }
        bool visible = true;
        if (root->view) {
            visible = swm_layout_is_view_visible(&s->layout, root->view);
        } else if (root->popup && root->popup->parent_view) {
            visible = swm_layout_is_view_visible(&s->layout, root->popup->parent_view);
        }
        if (visible || (now - surf->last_frame_done_ns) >= 500000000ULL) {
            surf->last_frame_done_ns = now;
            swm_surface_send_frame_done(surf, now_ms);
        }
    }
}

static void render_and_pace(struct swm_server *s) {
    if (!s->running) {
        return;
    }

    uint64_t now = swm_now_ns();
    double dt = s->last_frame_ns > 0
        ? (double)(now - s->last_frame_ns) / 1e9
        : (1.0 / 60.0);
    s->last_frame_ns = now;

    int next_ms = 0;
    bool animating = swm_layout_tick(&s->layout, dt, now, &next_ms);
    s->animating = animating;

    if (s->needs_redraw || animating) {
        s->needs_redraw = false;
        if (s->configure_pending) {
            s->configure_pending = false;
            swm_configure_all_views(s);
        }
        if (s->backend && s->backend->ops->prepare_frame) {
            s->backend->ops->prepare_frame(s->backend);
        }
        if (!s->backend || !s->backend->present_deferred) {
            swm_surfaces_flush_deferred_shm(s);
        }
        bool presented = true;
        if (s->backend && s->backend->ops->present_frame) {
            presented = s->backend->ops->present_frame(s->backend);
        } else if (s->vk) {
            presented = swm_vk_render_frame(s->vk, s);
        }
        if (!presented) {
            s->needs_redraw = true;
            if (!s->backend || !s->backend->present_deferred) {
                s->host_frame_pending = false;
            }
        }
        if (s->backend && s->backend->ops->request_frame) {
            s->backend->ops->request_frame(s->backend);
        }

        /* Only send frame_done when a frame was actually presented (GP4) */
        if (presented) {
            s->frame_done_pending = false;
            deliver_frame_done_callbacks(s, now);
            swm_screencopy_flush_pending(s);
        }
    } else if (s->frame_done_pending) {
        /* Frame-callback-only commit: deliver frame_done without GPU recomposite (GP6) */
        s->frame_done_pending = false;
        deliver_frame_done_callbacks(s, now);
    }

    /*
     * Host VBlank-aligned pacing:
     * - When DRM backend deferred presentation (inactive seat or pending page flip),
     *   do NOT 1 kHz busy-poll; on_page_flip / on_seat_enable will wake us (GP4).
     * - If animating & host frame callback is pending, let host VBlank wake us cleanly
     *   (plus a generous 32ms fallback only if host minimizes/occludes our nested window).
     * - If holding minimap (next_ms > 16), sleep exact hold duration (0 GPU frames!).
     * - When completely idle, disarm timer completely (0 CPU wakeups!).
     */
    if (s->backend && s->backend->present_deferred) {
        wl_event_source_timer_update(s->frame_timer, 0);
        s->frame_timer_armed = false;
        s->last_frame_ns = 0;
    } else if (s->needs_redraw) {
        wl_event_source_timer_update(s->frame_timer, s->host_frame_pending ? 32 : 1);
        s->frame_timer_armed = true;
    } else if (animating) {
        wl_event_source_timer_update(s->frame_timer, s->host_frame_pending ? 32 : next_ms);
        s->frame_timer_armed = true;
    } else if (next_ms > 0) {
        wl_event_source_timer_update(s->frame_timer, next_ms);
        s->frame_timer_armed = true;
        s->last_frame_ns = 0;
    } else {
        wl_event_source_timer_update(s->frame_timer, 0);
        s->frame_timer_armed = false;
        s->last_frame_ns = 0;
    }
}

static int on_frame_timer(void *data) {
    struct swm_server *s = data;
    s->frame_timer_armed = false;
    render_and_pace(s);
    return 0;
}

void swm_on_host_frame_done(struct swm_server *s) {
    if (!s || !s->running) return;
    s->host_frame_pending = false;
    bool anim_pending = s->animating ||
                        s->layout.cam_y.active || s->layout.overview_zoom.active ||
                        (s->layout.active_ws && s->layout.active_ws->cam_x.active) ||
                        s->layout.minimap_alpha > 0.0;
    if (s->needs_redraw || anim_pending || s->frame_done_pending) {
        render_and_pace(s);
    }
}

void swm_schedule_redraw(struct swm_server *s) {
    swm_pacing_schedule_redraw(s);
}

void swm_schedule_frame_done_only(struct swm_server *s) {
    swm_pacing_schedule_frame_done_only(s);
}

void swm_spawn_cmd(struct swm_server *s, const char *cmd) {
    if (!cmd || cmd[0] == '\0') return;
    pid_t pid = fork();
    if (pid != 0) {
        return;
    }
    /* Detach child into its own session, unblock signals (SS1), restore defaults */
    setsid();
    sigset_t mask;
    sigemptyset(&mask);
    sigprocmask(SIG_SETMASK, &mask, NULL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);

    if (s->socket_name) {
        setenv("WAYLAND_DISPLAY", s->socket_name, 1);
    }
    if (s->ipc_socket_path) {
        setenv("WLS_WM_SOCKET", s->ipc_socket_path, 1);
    }
    unsetenv("DISPLAY");

    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    fprintf(stderr, "[wls-wm] failed to exec '%s'\n", cmd);
    _exit(127);
}

static void print_usage(void) {
    printf("Usage: wls-wm [options] [WIDTH HEIGHT]\n"
           "Options:\n"
           "  -c, --config <path>   Load configuration from <path>\n"
           "      --drm             Force bare-metal DRM/KMS backend\n"
           "      --nested          Force nested Wayland window backend\n"
           "  -h, --help            Show this help message and exit\n"
           "  -v, --version         Print version and exit\n");
}

int main(int argc, char **argv) {
    int cli_w = 0;
    int cli_h = 0;
    const char *config_path = NULL;
    int cli_backend = -1; /* -1 = config/auto, 0 = nested, 1 = drm */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("wls-wm " SWM_VERSION "\n");
            return 0;
        } else if ((strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0) && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strcmp(argv[i], "--drm") == 0) {
            cli_backend = 1;
        } else if (strcmp(argv[i], "--nested") == 0) {
            cli_backend = 0;
        } else if (i + 1 < argc && atoi(argv[i]) >= 320 && atoi(argv[i + 1]) >= 240) {
            cli_w = atoi(argv[i]);
            cli_h = atoi(argv[i + 1]);
            i++;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* Auto-reap spawned child processes (no zombies) */

    struct swm_server server;
    memset(&server, 0, sizeof(server));
    server.running = true;
    server.overlay_dirty = true;

    swm_config_load_auto(&server.config, config_path);

    bool use_drm = false;
    if (cli_backend == 1) {
        use_drm = true;
    } else if (cli_backend == 0) {
        use_drm = false;
    } else if (server.config.backend_pref == SWM_BACKEND_DRM) {
        use_drm = true;
    } else if (server.config.backend_pref == SWM_BACKEND_NESTED) {
        use_drm = false;
    } else {
        const char *wd = getenv("WAYLAND_DISPLAY");
        use_drm = (!wd || wd[0] == '\0');
    }
    swm_config_resolve_mod(&server.config, use_drm);

    int width  = cli_w > 0 ? cli_w : server.config.output_w;
    int height = cli_h > 0 ? cli_h : server.config.output_h;
    double scale = server.config.output_scale > 0.0 ? server.config.output_scale : 1.0;

    server.display = wl_display_create();
    if (!server.display) {
        fprintf(stderr, "[wls-wm] failed to create wl_display\n");
        return 1;
    }
    server.loop = wl_display_get_event_loop(server.display);

    swm_layout_init(&server.layout, (double)width / scale, (double)height / scale, scale);
    swm_layout_apply_config(&server.layout, &server.config);

    if (!swm_wl_core_init(&server) ||
        !swm_data_device_init(&server) ||
        !swm_xdg_shell_init(&server) ||
        !swm_layer_shell_init(&server) ||
        !swm_protocols_ext_init(&server) ||
        !swm_text_input_init(&server) ||
        !swm_dmabuf_init(&server)) {
        fprintf(stderr, "[wls-wm] failed to initialize Wayland globals\n");
        return 1;
    }

    if (use_drm) {
        server.backend = swm_backend_drm_create(&server, width, height, server.config.output_hz);
        if (!server.backend) {
            return 1;
        }
        if (server.backend->ops->get_size) {
            server.backend->ops->get_size(server.backend, &width, &height);
        }
        swm_layout_resize_viewport(&server.layout, (double)width / scale, (double)height / scale, scale);
    } else {
        server.backend = swm_backend_nested_create(&server, width, height);
        if (!server.backend) {
            return 1;
        }
        /* Host compositor (e.g. niri) may have configured a different window size during startup */
        if (server.backend->ops->get_size) {
            server.backend->ops->get_size(server.backend, &width, &height);
        }
        swm_layout_resize_viewport(&server.layout, (double)width / scale, (double)height / scale, scale);

        server.vk = swm_vk_create_wayland(
            server.backend->ops->get_wl_display(server.backend),
            server.backend->ops->get_wl_surface(server.backend),
            (uint32_t)width, (uint32_t)height);
        if (!server.vk) {
            fprintf(stderr, "[wls-wm] failed to initialize Vulkan renderer\n");
            server.backend->ops->destroy(server.backend);
            return 1;
        }
    }

    server.socket_name = wl_display_add_socket_auto(server.display);
    if (!server.socket_name) {
        fprintf(stderr, "[wls-wm] failed to bind Wayland socket\n");
        return 1;
    }

    if (swm_ipc_init(&server, NULL, on_ipc_action)) {
        setenv("WLS_WM_SOCKET", server.ipc_socket_path, 1);
    }

    /* Export session environment to D-Bus / systemd user activation (0 new libs) */
    const char *cur_desktop = getenv("XDG_CURRENT_DESKTOP");
    if (!cur_desktop || cur_desktop[0] == '\0') {
        setenv("XDG_CURRENT_DESKTOP", "wls-wm", 1);
    }
    const char *sess_type = getenv("XDG_SESSION_TYPE");
    if (!sess_type || sess_type[0] == '\0') {
        setenv("XDG_SESSION_TYPE", "wayland", 1);
    }
    swm_spawn_cmd(&server,
                  "dbus-update-activation-environment --systemd "
                  "WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE WLS_WM_SOCKET >/dev/null 2>&1");

    /* Launch configured startup programs (e.g. wls-topbar) once sockets are ready */
    for (int i = 0; i < server.config.autostart_count; i++) {
        fprintf(stderr, "[wls-wm] autostart: %s\n", server.config.autostart[i]);
        swm_spawn_cmd(&server, server.config.autostart[i]);
    }

    struct wl_event_source *sigint = wl_event_loop_add_signal(server.loop, SIGINT, on_signal, &server);
    struct wl_event_source *sigterm = wl_event_loop_add_signal(server.loop, SIGTERM, on_signal, &server);
    server.frame_timer = wl_event_loop_add_timer(server.loop, on_frame_timer, &server);
    server.edge_timer = wl_event_loop_add_timer(server.loop, on_edge_timer, &server);

    char mod_str[48] = { 0 };
    if (server.config.mod_mask & SWM_MOD_SUPER) strcat(mod_str, "Super+");
    if (server.config.mod_mask & SWM_MOD_ALT)   strcat(mod_str, "Alt+");
    if (server.config.mod_mask & SWM_MOD_CTRL)  strcat(mod_str, "Ctrl+");
    if (server.config.mod_mask & SWM_MOD_SHIFT) strcat(mod_str, "Shift+");
    size_t ml = strlen(mod_str);
    if (ml > 0) mod_str[ml - 1] = '\0';

    fprintf(stderr,
            "[wls-wm] running on WAYLAND_DISPLAY=%s (Vulkan %s %dx%d@%dHz, mod=%s, ipc=%s, config=%s)\n",
            server.socket_name,
            use_drm ? "DRM/KMS" : "nested",
            width, height, server.config.output_hz,
            mod_str[0] ? mod_str : "none",
            server.ipc_socket_path ? server.ipc_socket_path : "disabled",
            server.config.path ? server.config.path : "built-in defaults");

    swm_schedule_redraw(&server);
    wl_display_run(server.display);

    swm_ipc_finish(&server);
    wl_event_source_remove(server.edge_timer);
    wl_event_source_remove(server.frame_timer);
    wl_event_source_remove(sigint);
    wl_event_source_remove(sigterm);

    swm_vk_destroy(server.vk);
    server.backend->ops->destroy(server.backend);
    swm_wl_core_finish(&server);
    swm_layout_finish(&server.layout);
    swm_config_free(&server.config);
    wl_display_destroy(server.display);
    return 0;
}
