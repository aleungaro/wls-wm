#include "server.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int on_edge_timer(void *data) {
    struct swm_server *s = data;
    if (!s->running || s->show_hotkeys || s->active_edge == SWM_EDGE_NONE || s->edge_fired) {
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

static int on_frame_timer(void *data) {
    struct swm_server *s = data;
    if (!s->running) {
        return 0;
    }

    uint64_t now = swm_now_ns();
    double dt = s->last_frame_ns > 0
        ? (double)(now - s->last_frame_ns) / 1e9
        : (1.0 / 60.0);
    s->last_frame_ns = now;

    int next_ms = 0;
    bool animating = swm_layout_tick(&s->layout, dt, now, &next_ms);

    if (s->needs_redraw || animating) {
        s->needs_redraw = false;
        if (s->vk) {
            swm_vk_render_frame(s->vk, s);
        }
        if (s->backend && s->backend->ops->request_frame) {
            s->backend->ops->request_frame(s->backend);
        }

        /* Notify visible surfaces immediately; throttle occluded off-screen columns to 2 Hz */
        uint32_t now_ms = (uint32_t)(now / 1000000ULL);
        struct swm_surface *surf;
        wl_list_for_each(surf, &s->surfaces, link) {
            bool visible = true;
            if (surf->view && surf->view->column) {
                visible = swm_layout_is_column_visible(&s->layout, surf->view->column);
            }
            if (visible || (now - surf->last_frame_done_ns) >= 500000000ULL) {
                surf->last_frame_done_ns = now;
                swm_surface_send_frame_done(surf, now_ms);
            }
        }
    }

    /* Zero idle wakeups: only re-arm timer if animation, hold-timer, or redraw is pending */
    if (s->needs_redraw) {
        wl_event_source_timer_update(s->frame_timer, 1);
    } else if (next_ms > 0) {
        wl_event_source_timer_update(s->frame_timer, next_ms);
        if (!animating) {
            s->last_frame_ns = 0; /* Reset dt across long hold sleep */
        }
    } else {
        s->last_frame_ns = 0;
    }
    return 0;
}

void swm_schedule_redraw(struct swm_server *s) {
    if (!s || !s->frame_timer) return;
    if (!s->needs_redraw) {
        s->needs_redraw = true;
        wl_event_source_timer_update(s->frame_timer, 1);
    }
}

void swm_spawn_cmd(struct swm_server *s, const char *cmd) {
    if (!cmd || cmd[0] == '\0') return;
    pid_t pid = fork();
    if (pid != 0) {
        return;
    }
    /* Detach child into its own session and restore default signal dispositions */
    setsid();
    signal(SIGPIPE, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);

    if (s->socket_name) {
        setenv("WAYLAND_DISPLAY", s->socket_name, 1);
    }
    unsetenv("DISPLAY");

    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    fprintf(stderr, "[scrollwm] failed to exec '%s'\n", cmd);
    _exit(127);
}

int main(int argc, char **argv) {
    int width = 1280;
    int height = 720;
    const char *config_path = NULL;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0) && i + 1 < argc) {
            config_path = argv[++i];
        } else if (i + 1 < argc && atoi(argv[i]) >= 320 && atoi(argv[i + 1]) >= 240) {
            width = atoi(argv[i]);
            height = atoi(argv[i + 1]);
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

    server.display = wl_display_create();
    if (!server.display) {
        fprintf(stderr, "[scrollwm] failed to create wl_display\n");
        return 1;
    }
    server.loop = wl_display_get_event_loop(server.display);

    swm_layout_init(&server.layout, (double)width, (double)height, 1.0);
    swm_layout_apply_config(&server.layout, &server.config);

    if (!swm_wl_core_init(&server) ||
        !swm_xdg_shell_init(&server) ||
        !swm_dmabuf_init(&server)) {
        fprintf(stderr, "[scrollwm] failed to initialize Wayland globals\n");
        return 1;
    }

    server.backend = swm_backend_nested_create(&server, width, height);
    if (!server.backend) {
        return 1;
    }

    server.vk = swm_vk_create_wayland(
        server.backend->ops->get_wl_display(server.backend),
        server.backend->ops->get_wl_surface(server.backend),
        (uint32_t)width, (uint32_t)height);
    if (!server.vk) {
        fprintf(stderr, "[scrollwm] failed to initialize Vulkan renderer\n");
        server.backend->ops->destroy(server.backend);
        return 1;
    }

    server.socket_name = wl_display_add_socket_auto(server.display);
    if (!server.socket_name) {
        fprintf(stderr, "[scrollwm] failed to bind Wayland socket\n");
        return 1;
    }

    struct wl_event_source *sigint = wl_event_loop_add_signal(server.loop, SIGINT, on_signal, &server);
    struct wl_event_source *sigterm = wl_event_loop_add_signal(server.loop, SIGTERM, on_signal, &server);
    server.frame_timer = wl_event_loop_add_timer(server.loop, on_frame_timer, &server);
    server.edge_timer = wl_event_loop_add_timer(server.loop, on_edge_timer, &server);

    fprintf(stderr,
            "[scrollwm] running on WAYLAND_DISPLAY=%s (Vulkan nested %dx%d, config=%s)\n",
            server.socket_name, width, height,
            server.config.path ? server.config.path : "built-in defaults");

    swm_schedule_redraw(&server);
    wl_display_run(server.display);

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
