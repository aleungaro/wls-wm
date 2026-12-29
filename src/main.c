#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

/* Pre-saved IPC socket path for async-signal-safe fatal signal cleanup */
static char g_fatal_ipc_path[108];
static volatile sig_atomic_t g_in_fatal_signal = 0;

static void write_stderr_literal(const char *msg, size_t len) {
    while (len > 0) {
        ssize_t n = write(STDERR_FILENO, msg, len);
        if (n <= 0) break;
        msg += n;
        len -= (size_t)n;
    }
}

static void on_fatal_signal(int sig) {
    if (g_in_fatal_signal) {
        _exit(128 + sig);
    }
    g_in_fatal_signal = 1;

    const char *msg = "[wls-wm] FATAL signal received — cleaning up IPC socket and aborting\n";
    size_t len = sizeof("[wls-wm] FATAL signal received — cleaning up IPC socket and aborting\n") - 1;
    switch (sig) {
    case SIGSEGV:
        msg = "[wls-wm] FATAL SIGSEGV — cleaning up IPC socket and aborting\n";
        len = sizeof("[wls-wm] FATAL SIGSEGV — cleaning up IPC socket and aborting\n") - 1;
        break;
    case SIGABRT:
        msg = "[wls-wm] FATAL SIGABRT — cleaning up IPC socket and aborting\n";
        len = sizeof("[wls-wm] FATAL SIGABRT — cleaning up IPC socket and aborting\n") - 1;
        break;
    case SIGBUS:
        msg = "[wls-wm] FATAL SIGBUS — cleaning up IPC socket and aborting\n";
        len = sizeof("[wls-wm] FATAL SIGBUS — cleaning up IPC socket and aborting\n") - 1;
        break;
    case SIGFPE:
        msg = "[wls-wm] FATAL SIGFPE — cleaning up IPC socket and aborting\n";
        len = sizeof("[wls-wm] FATAL SIGFPE — cleaning up IPC socket and aborting\n") - 1;
        break;
    default:
        break;
    }
    write_stderr_literal(msg, len);
    if (g_fatal_ipc_path[0] != '\0') {
        unlink(g_fatal_ipc_path);
    }

    struct sigaction sa = { 0 };
    sa.sa_handler = SIG_DFL;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);

    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, sig);
    sigprocmask(SIG_UNBLOCK, &unblock, NULL);

    raise(sig);
    _exit(128 + sig);
}

static void install_fatal_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

static bool has_systemd_user_session(void) {
    const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
    if (!xdg_rt || xdg_rt[0] == '\0') return false;
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/systemd/private", xdg_rt);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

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
    if (strcmp(act, "focus-output") == 0) {
        if (s->session_lock_active) return false;
        swm_execute_action(s, SWM_ACT_FOCUS_OUTPUT, arg ? arg : "next");
        return true;
    }
    if (strcmp(act, "move-to-output") == 0) {
        if (s->session_lock_active) return false;
        swm_execute_action(s, SWM_ACT_MOVE_TO_OUTPUT, arg ? arg : "next");
        return true;
    }

    /* Raw shell 'spawn' is intentionally disallowed over IPC */
    enum swm_action_type type = swm_parse_action_name(act);
    if (type == SWM_ACT_NONE) {
        return false;
    }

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
    swm_log(SWM_LOG_INFO, "wls-wm", "received signal %d; shutting down cleanly", sig);
    s->running = false;
    wl_display_terminate(s->display);
    return 0;
}

static int on_sighup(int sig, void *data) {
    struct swm_server *s = data;
    (void)sig;
    swm_log(SWM_LOG_INFO, "wls-wm", "received SIGHUP; reloading configuration");
    swm_reload_config_atomic(s);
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
                s->present_retry_ms = swm_present_backoff_next(s->present_retry_ms);
            }
        } else {
            s->present_retry_ms = 0;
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
        if (s->vk) {
            swm_pacing_schedule_release_poll(s, swm_vk_has_pending_releases(s->vk));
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
     * - On non-deferred present failure, apply exponential backoff (2->4->...->100ms).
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
        int retry_ms = s->host_frame_pending
            ? 32
            : (s->present_retry_ms > 0 ? (int)s->present_retry_ms : 1);
        wl_event_source_timer_update(s->frame_timer, retry_ms);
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

static int on_release_timer(void *data) {
    struct swm_server *s = data;
    s->release_timer_armed = false;
    if (!s || !s->running || !s->vk) return 0;
    swm_vk_poll_releases(s->vk);
    swm_vk_reclaim_idle_memory(s->vk, swm_now_ns());
    if (swm_vk_has_pending_releases(s->vk)) {
        swm_pacing_schedule_release_poll(s, true);
    }
    return 0;
}

void swm_on_host_frame_done(struct swm_server *s) {
    if (!s || !s->running) return;
    s->host_frame_pending = false;
    if (s->vk) {
        swm_vk_poll_releases(s->vk);
        swm_pacing_schedule_release_poll(s, swm_vk_has_pending_releases(s->vk));
    }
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

    /* Build child envp strictly pre-fork so the child only executes async-signal-safe calls
     * (never setenv/unsetenv/fprintf after fork while Vulkan ICD threads are live). */
    size_t env_cnt = 0;
    if (environ) {
        while (environ[env_cnt] != NULL) env_cnt++;
    }
    char **child_envp = malloc((env_cnt + 4u) * sizeof(char *));
    if (!child_envp) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "malloc() failed for spawn envp");
        return;
    }

    char wl_env[160];
    char ipc_env[256];
    bool has_wl_env = false;
    bool has_ipc_env = false;
    if (s && s->socket_name && s->socket_name[0] != '\0') {
        int n = snprintf(wl_env, sizeof(wl_env), "WAYLAND_DISPLAY=%s", s->socket_name);
        has_wl_env = (n > 0 && (size_t)n < sizeof(wl_env));
    }
    if (s && s->ipc_socket_path && s->ipc_socket_path[0] != '\0') {
        int n = snprintf(ipc_env, sizeof(ipc_env), "WLS_WM_SOCKET=%s", s->ipc_socket_path);
        has_ipc_env = (n > 0 && (size_t)n < sizeof(ipc_env));
    }

    size_t out_cnt = 0;
    if (environ) {
        for (size_t i = 0; i < env_cnt; i++) {
            const char *e = environ[i];
            if (strncmp(e, "DISPLAY=", 8) == 0) continue;
            if (has_wl_env && strncmp(e, "WAYLAND_DISPLAY=", 16) == 0) continue;
            if (has_ipc_env && strncmp(e, "WLS_WM_SOCKET=", 14) == 0) continue;
            child_envp[out_cnt++] = (char *)e;
        }
    }
    if (has_wl_env) child_envp[out_cnt++] = wl_env;
    if (has_ipc_env) child_envp[out_cnt++] = ipc_env;
    child_envp[out_cnt] = NULL;

    char *argv_sh[4] = { "sh", "-c", (char *)cmd, NULL };

    pid_t pid = fork();
    if (pid < 0) {
        int saved_errno = errno;
        free(child_envp);
        swm_log(SWM_LOG_ERROR, "wls-wm", "fork() failed for '%s': %s", cmd, strerror(saved_errno));
        return;
    }
    if (pid != 0) {
        free(child_envp);
        return;
    }

    /* Child: async-signal-safe operations ONLY (setsid, open, dup2, close, sig*, execve, write, _exit) */
    setsid();
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
    }
    sigset_t mask;
    sigemptyset(&mask);
    sigprocmask(SIG_SETMASK, &mask, NULL);
    struct sigaction sa_dfl;
    memset(&sa_dfl, 0, sizeof(sa_dfl));
    sa_dfl.sa_handler = SIG_DFL;
    sigemptyset(&sa_dfl.sa_mask);
    sigaction(SIGPIPE, &sa_dfl, NULL);
    sigaction(SIGCHLD, &sa_dfl, NULL);
    sigaction(SIGHUP, &sa_dfl, NULL);
    sigaction(SIGSEGV, &sa_dfl, NULL);
    sigaction(SIGABRT, &sa_dfl, NULL);
    sigaction(SIGBUS, &sa_dfl, NULL);
    sigaction(SIGFPE, &sa_dfl, NULL);

    execve("/bin/sh", argv_sh, child_envp);
    static const char fail_msg[] = "[wls-wm] execve(/bin/sh) failed\n";
    write_stderr_literal(fail_msg, sizeof(fail_msg) - 1);
    _exit(127);
}

static void print_usage(void) {
    printf("Usage: wls-wm [options] [WIDTH HEIGHT]\n"
           "Options:\n"
           "  -c, --config <path>   Load configuration from <path>\n"
           "      --check-config    Validate configuration and exit (0 = ok, 1 = error)\n"
           "      --log <path>      Append structured logs to <path>\n"
           "      --drm             Force bare-metal DRM/KMS backend\n"
           "      --nested          Force nested Wayland window backend\n"
           "  -h, --help            Show this help message and exit\n"
           "  -v, -V, --version     Print version and exit\n");
}

static int run_check_config(const char *config_path) {
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);

    char resolved[560];
    const char *target = NULL;
    bool explicit_path = false;
    if (config_path && config_path[0] != '\0') {
        target = config_path;
        explicit_path = true;
    } else {
        const char *env_cfg = getenv("WLS_WM_CONFIG");
        if (!env_cfg || env_cfg[0] == '\0') env_cfg = getenv("SCROLLWM_CONFIG");
        if (env_cfg && env_cfg[0] != '\0') {
            target = env_cfg;
            explicit_path = true;
        } else if (swm_config_resolve_default_path(resolved, sizeof(resolved)) &&
                   access(resolved, F_OK) == 0) {
            target = resolved;
        }
    }

    if (target) {
        if (!swm_config_load_file(&cfg, target)) {
            fprintf(stderr, "wls-wm: config check failed for '%s'\n", target);
            swm_config_free(&cfg);
            return 1;
        }
    } else if (explicit_path) {
        fprintf(stderr, "wls-wm: config file not found\n");
        swm_config_free(&cfg);
        return 1;
    }

    if (!swm_config_validate_xkb(&cfg)) {
        fprintf(stderr, "wls-wm: config check failed: invalid XKB config (layout='%s' variant='%s' options='%s')\n",
                cfg.xkb_layout ? cfg.xkb_layout : "",
                cfg.xkb_variant ? cfg.xkb_variant : "",
                cfg.xkb_options ? cfg.xkb_options : "");
        swm_config_free(&cfg);
        return 1;
    }

    if (target) {
        printf("wls-wm: config OK (%s)\n", target);
    } else {
        printf("wls-wm: config OK (built-in defaults)\n");
    }
    swm_config_free(&cfg);
    return 0;
}

int main(int argc, char **argv) {
    int cli_w = 0;
    int cli_h = 0;
    const char *config_path = NULL;
    const char *log_path = NULL;
    bool check_config = false;
    int cli_backend = -1; /* -1 = config/auto, 0 = nested, 1 = drm */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "-V") == 0 ||
                   strcmp(argv[i], "--version") == 0) {
            printf("wls-wm " SWM_VERSION "\n");
            return 0;
        } else if (strcmp(argv[i], "--check-config") == 0) {
            check_config = true;
        } else if (strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "wls-wm: %s requires a path argument\n", argv[i]);
                return 1;
            }
            config_path = argv[++i];
        } else if (strcmp(argv[i], "--log") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "wls-wm: --log requires a path argument\n");
                return 1;
            }
            log_path = argv[++i];
        } else if (strcmp(argv[i], "--drm") == 0) {
            cli_backend = 1;
        } else if (strcmp(argv[i], "--nested") == 0) {
            cli_backend = 0;
        } else if (i + 1 < argc && atoi(argv[i]) >= 320 && atoi(argv[i + 1]) >= 240) {
            cli_w = atoi(argv[i]);
            cli_h = atoi(argv[i + 1]);
            i++;
        } else {
            fprintf(stderr, "wls-wm: unknown argument '%s' (use --help)\n", argv[i]);
            return 1;
        }
    }

    swm_log_init(NULL, log_path);

    if (check_config) {
        int rc = run_check_config(config_path);
        swm_log_finish();
        return rc;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* Auto-reap spawned child processes (no zombies) */
    install_fatal_signal_handlers();

    int exit_code = 1;
    bool layout_init = false;
    bool wl_core_init = false;
    bool dmabuf_init = false;
    bool ipc_init = false;
    bool systemd_started = false;
    struct wl_event_source *sigint = NULL;
    struct wl_event_source *sigterm = NULL;
    struct wl_event_source *sighup = NULL;

    struct swm_server server;
    memset(&server, 0, sizeof(server));
    server.running = true;
    server.overlay_dirty = true;
    server.start_time_ns = swm_now_ns();
    server.xkb_keymap_fd = -1;
    server.drm_syncobj_fd = -1;
    server.dmabuf_fmt_fd = -1;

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
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to create wl_display");
        goto cleanup;
    }
    server.loop = wl_display_get_event_loop(server.display);

    swm_layout_init(&server.layout, (double)width / scale, (double)height / scale, scale);
    layout_init = true;
    swm_layout_apply_config(&server.layout, &server.config);

    if (!swm_wl_core_init(&server)) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to initialize Wayland core globals");
        goto cleanup;
    }
    wl_core_init = true;

    if (!swm_data_device_init(&server) ||
        !swm_xdg_shell_init(&server) ||
        !swm_layer_shell_init(&server) ||
        !swm_protocols_ext_init(&server) ||
        !swm_text_input_init(&server) ||
        !swm_dmabuf_init(&server)) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to initialize Wayland protocol globals");
        goto cleanup;
    }
    dmabuf_init = true;

    if (!swm_syncobj_init(&server) ||
        !swm_output_mgmt_init(&server)) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to initialize syncobj/output_mgmt globals");
        goto cleanup;
    }

    if (use_drm) {
        int drm_req_w = (cli_w > 0 || !server.config.output_res_auto) ? width : 0;
        int drm_req_h = (cli_h > 0 || !server.config.output_res_auto) ? height : 0;
        int drm_req_hz = (cli_w > 0 || !server.config.output_res_auto) ? server.config.output_hz : 0;
        server.backend = swm_backend_drm_create(&server, drm_req_w, drm_req_h, drm_req_hz);
        if (!server.backend) {
            goto cleanup;
        }
        if (server.backend->ops->get_size) {
            server.backend->ops->get_size(server.backend, &width, &height);
        }
        scale = server.config.output_scale > 0.0 ? server.config.output_scale : 1.0;
        swm_layout_resize_viewport(&server.layout, (double)width / scale, (double)height / scale, scale);
    } else {
        server.backend = swm_backend_nested_create(&server, width, height);
        if (!server.backend) {
            goto cleanup;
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
            swm_log(SWM_LOG_ERROR, "wls-wm", "failed to initialize Vulkan renderer");
            goto cleanup;
        }
        swm_vk_set_server(server.vk, &server);
    }

    server.socket_name = wl_display_add_socket_auto(server.display);
    if (!server.socket_name) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to bind Wayland socket");
        goto cleanup;
    }

    if (swm_ipc_init(&server, NULL, on_ipc_action)) {
        ipc_init = true;
        setenv("WLS_WM_SOCKET", server.ipc_socket_path, 1);
        snprintf(g_fatal_ipc_path, sizeof(g_fatal_ipc_path), "%s", server.ipc_socket_path);
    }

    /* Export session environment to D-Bus / systemd user activation strictly on bare-metal DRM
     * so nested sessions never overwrite the host compositor's WAYLAND_DISPLAY or stop its portals. */
    if (use_drm) {
        const char *cur_desktop = getenv("XDG_CURRENT_DESKTOP");
        if (!cur_desktop || cur_desktop[0] == '\0') {
            setenv("XDG_CURRENT_DESKTOP", "wls-wm", 1);
        }
        const char *sess_type = getenv("XDG_SESSION_TYPE");
        if (!sess_type || sess_type[0] == '\0') {
            setenv("XDG_SESSION_TYPE", "wayland", 1);
        }
        swm_spawn_cmd(&server,
                      "command -v dbus-update-activation-environment >/dev/null 2>&1 && "
                      "dbus-update-activation-environment --systemd "
                      "WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE WLS_WM_SOCKET >/dev/null 2>&1");

        if (has_systemd_user_session()) {
            systemd_started = true;
            swm_spawn_cmd(&server,
                          "command -v systemctl >/dev/null 2>&1 && "
                          "systemctl --user import-environment "
                          "WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE WLS_WM_SOCKET >/dev/null 2>&1 && "
                          "systemctl --user start --no-block graphical-session.target >/dev/null 2>&1");
        }
    }

    /* Launch configured startup programs (e.g. wls-topbar) once sockets are ready */
    for (int i = 0; i < server.config.autostart_count; i++) {
        swm_log(SWM_LOG_DEBUG, "wls-wm", "autostart: %s", server.config.autostart[i]);
        swm_spawn_cmd(&server, server.config.autostart[i]);
    }

    sigint = wl_event_loop_add_signal(server.loop, SIGINT, on_signal, &server);
    sigterm = wl_event_loop_add_signal(server.loop, SIGTERM, on_signal, &server);
    sighup = wl_event_loop_add_signal(server.loop, SIGHUP, on_sighup, &server);
    server.frame_timer = wl_event_loop_add_timer(server.loop, on_frame_timer, &server);
    server.release_timer = wl_event_loop_add_timer(server.loop, on_release_timer, &server);
    server.edge_timer = wl_event_loop_add_timer(server.loop, on_edge_timer, &server);
    if (!sigint || !sigterm || !sighup || !server.frame_timer || !server.release_timer || !server.edge_timer) {
        swm_log(SWM_LOG_ERROR, "wls-wm", "failed to register event loop sources");
        goto cleanup;
    }

    char mod_str[48] = { 0 };
    if (server.config.mod_mask & SWM_MOD_SUPER) strcat(mod_str, "Super+");
    if (server.config.mod_mask & SWM_MOD_ALT)   strcat(mod_str, "Alt+");
    if (server.config.mod_mask & SWM_MOD_CTRL)  strcat(mod_str, "Ctrl+");
    if (server.config.mod_mask & SWM_MOD_SHIFT) strcat(mod_str, "Shift+");
    size_t ml = strlen(mod_str);
    if (ml > 0) mod_str[ml - 1] = '\0';

    swm_log(SWM_LOG_INFO, "wls-wm",
            "running on WAYLAND_DISPLAY=%s (Vulkan %s %dx%d@%dHz, mod=%s, ipc=%s, config=%s)",
            server.socket_name,
            use_drm ? "DRM/KMS" : "nested",
            width, height, server.config.output_hz,
            mod_str[0] ? mod_str : "none",
            server.ipc_socket_path ? server.ipc_socket_path : "disabled",
            server.config.path ? server.config.path : "built-in defaults");

    swm_schedule_redraw(&server);
    wl_display_run(server.display);
    exit_code = server.fatal_exit_code;

cleanup:
    if (use_drm && systemd_started) {
        swm_spawn_cmd(&server,
                      "command -v systemctl >/dev/null 2>&1 && { "
                      "systemctl --user stop --no-block graphical-session.target >/dev/null 2>&1; "
                      "systemctl --user unset-environment WAYLAND_DISPLAY WLS_WM_SOCKET >/dev/null 2>&1; "
                      "}");
    }
    g_fatal_ipc_path[0] = '\0';
    if (ipc_init) {
        swm_ipc_finish(&server);
    }

    if (server.edge_timer) wl_event_source_remove(server.edge_timer);
    if (server.release_timer) wl_event_source_remove(server.release_timer);
    if (server.frame_timer) wl_event_source_remove(server.frame_timer);
    if (sigint) wl_event_source_remove(sigint);
    if (sigterm) wl_event_source_remove(sigterm);
    if (sighup) wl_event_source_remove(sighup);

    /* Destroy client resources while VkDevice and DRM backend are still alive so
     * surface/dmabuf/syncobj destructors never dereference freed Vulkan/DRM state. */
    if (server.display) {
        wl_display_destroy_clients(server.display);
    }
    if (server.vk) {
        swm_vk_destroy(server.vk);
        server.vk = NULL;
    }
    if (server.backend) {
        server.backend->ops->destroy(server.backend);
        server.backend = NULL;
    }
    if (dmabuf_init) {
        swm_dmabuf_finish(&server);
    }
    if (wl_core_init) {
        swm_wl_core_finish(&server);
    }
    if (layout_init) {
        swm_layout_finish(&server.layout);
    }
    swm_config_free(&server.config);
    if (server.display) {
        wl_display_destroy(server.display);
    }
    swm_log_finish();
    return exit_code;
}
