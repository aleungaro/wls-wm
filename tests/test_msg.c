#define _GNU_SOURCE
#include "server.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Stubs required by layout/overlay/screencopy when linking without Vulkan/main */
bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height) {
    (void)vk; (void)rgba_pixels; (void)width; (void)height;
    return true;
}
bool swm_vk_get_extent(const struct swm_vk *vk, uint32_t *out_w, uint32_t *out_h) {
    (void)vk; (void)out_w; (void)out_h;
    return false;
}
bool swm_vk_readback_region(struct swm_vk *vk, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h,
                            void *dst_pixels, uint32_t dst_stride) {
    (void)vk; (void)x; (void)y; (void)w; (void)h; (void)dst_pixels; (void)dst_stride;
    return false;
}
void swm_schedule_redraw(struct swm_server *s) { (void)s; }
void swm_configure_all_views(struct swm_server *s) { (void)s; }
void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view) { (void)s; (void)view; }
void swm_seat_leave_lock_surface(struct swm_server *s) { (void)s; }
void swm_seat_sync_lock_focus(struct swm_server *s, bool locked) { (void)s; (void)locked; }
void swm_popups_dismiss_all(struct swm_server *s) { (void)s; }
struct wl_resource *swm_seat_active_ptr_surface_res(struct swm_server *s) { (void)s; return NULL; }
bool swm_seat_client_has_keyboard_focus(struct swm_server *s, struct wl_client *c) { (void)s; (void)c; return false; }
bool swm_seat_client_has_pointer_focus(struct swm_server *s, struct wl_client *c) { (void)s; (void)c; return false; }
struct swm_surface *swm_seat_surface_at(struct swm_server *s, double x, double y,
                                        double *ox, double *oy) {
    (void)s; (void)x; (void)y; (void)ox; (void)oy; return NULL;
}
void swm_seat_send_key(struct swm_server *s, uint32_t t, uint32_t k, uint32_t st) {
    (void)s; (void)t; (void)k; (void)st;
}
void swm_seat_send_modifiers(struct swm_server *s) { (void)s; }
void swm_seat_clear_pointer_focus(struct swm_server *s) { (void)s; }
const char *swm_output_resource_name(struct wl_resource *output_res) {
    (void)output_res; return "nested";
}
bool swm_output_resource_is_primary(struct wl_resource *output_res) {
    (void)output_res; return true;
}
int swm_output_resource_head_idx(const struct swm_server *s, struct wl_resource *output_res) {
    (void)s; (void)output_res; return 0;
}

static bool test_msg_on_action(struct swm_server *s, const char *act, const char *arg) {
    if (strcmp(act, "focus-column") == 0 && arg) {
        return swm_layout_focus_column(&s->layout, atoi(arg));
    }
    if (strcmp(act, "focus-workspace") == 0 && arg) {
        return swm_layout_focus_workspace(&s->layout, atoi(arg));
    }
    return false;
}

static int run_msg_cli(const char *sock_path, const char *const argv_in[],
                       char *out_buf, size_t out_cap) {
    int pfd[2];
    assert(pipe(pfd) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *args[12];
        int k = 0;
        args[k++] = "./build/wls-wm-msg";
        if (sock_path) {
            args[k++] = "-s";
            args[k++] = (char *)(uintptr_t)sock_path;
        }
        for (int i = 0; argv_in[i] && k < 11; i++) {
            args[k++] = (char *)(uintptr_t)argv_in[i];
        }
        args[k] = NULL;
        execv("./build/wls-wm-msg", args);
        _exit(127);
    }

    close(pfd[1]);
    size_t pos = 0;
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    for (;;) {
        char tmp[512];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (out_buf && pos + 1 < out_cap) {
            size_t take = (size_t)n;
            if (take > out_cap - 1 - pos) take = out_cap - 1 - pos;
            memcpy(out_buf + pos, tmp, take);
            pos += take;
            out_buf[pos] = '\0';
        }
    }
    close(pfd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

static volatile sig_atomic_t g_srv_stop = 0;
static void on_srv_term(int sig) { (void)sig; g_srv_stop = 1; }

int main(void) {
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "/tmp/wls_wm_cli_msg_%ld.sock", (long)getpid());
    unlink(sock_path);

    int ready_pipe[2];
    assert(pipe(ready_pipe) == 0);

    pid_t srv_pid = fork();
    assert(srv_pid >= 0);

    if (srv_pid == 0) {
        /* Child: run live swm_ipc server */
        close(ready_pipe[0]);
        signal(SIGTERM, on_srv_term);

        struct swm_server s;
        memset(&s, 0, sizeof(s));
        s.display = wl_display_create();
        assert(s.display != NULL);
        s.loop = wl_display_get_event_loop(s.display);
        s.start_time_ns = swm_now_ns() - 10000000ULL;
        s.diag_vk_device_lost = 0;
        s.diag_flip_timeouts = 3;
        s.session_lock_active = false;
        swm_config_init_defaults(&s.config);
        swm_layout_init(&s.layout, 1920.0, 1080.0, 1.25);

        /* Populate 2 enabled multi-output heads to test "outputs":[...] over real wire */
        s.output_head_count = 2;
        s.active_output_idx = 0;
        snprintf(s.output_heads[0].name, sizeof(s.output_heads[0].name), "eDP-1");
        s.output_heads[0].enabled = true;
        s.output_heads[0].focused = true;
        s.output_heads[0].active_workspace = 0;
        s.output_heads[0].scale = 1.25;
        s.output_heads[0].x = 0;
        s.output_heads[0].y = 0;
        s.output_heads[0].mode_count = 1;
        s.output_heads[0].current_mode_idx = 0;
        s.output_heads[0].modes[0] = (struct swm_output_head_mode){ 1920, 1080, 60000, true };

        snprintf(s.output_heads[1].name, sizeof(s.output_heads[1].name), "DP-1");
        s.output_heads[1].enabled = true;
        s.output_heads[1].focused = false;
        s.output_heads[1].active_workspace = 1;
        s.output_heads[1].scale = 1.0;
        s.output_heads[1].x = 1536;
        s.output_heads[1].y = 0;
        s.output_heads[1].mode_count = 1;
        s.output_heads[1].current_mode_idx = 0;
        s.output_heads[1].modes[0] = (struct swm_output_head_mode){ 2560, 1440, 144000, true };

        struct swm_view v0 = { .id = 1, .mapped = true, .app_id = "wls-term", .title = "term0" };
        struct swm_view v1 = { .id = 2, .mapped = true, .app_id = "firefox",  .title = "browser" };
        swm_layout_add_view(&s.layout, &v0);
        swm_layout_add_view(&s.layout, &v1);
        swm_layout_toggle_sticky(&s.layout);

        assert(swm_ipc_init(&s, sock_path, test_msg_on_action));
        assert(write(ready_pipe[1], "R", 1) == 1);
        close(ready_pipe[1]);

        while (!g_srv_stop) {
            wl_event_loop_dispatch(s.loop, 20);
        }

        swm_ipc_finish(&s);
        swm_layout_remove_view(&s.layout, &v0);
        swm_layout_remove_view(&s.layout, &v1);
        swm_layout_finish(&s.layout);
        swm_config_free(&s.config);
        wl_display_destroy(s.display);
        _exit(0);
    }

    close(ready_pipe[1]);
    char ready_byte = 0;
    assert(read(ready_pipe[0], &ready_byte, 1) == 1 && ready_byte == 'R');
    close(ready_pipe[0]);

    char out[4096];

    /* 1. --version and -V exit 0; --help exits 0 on stdout; bare -s exits 1 */
    const char *ver_args[] = { "--version", NULL };
    int rc = run_msg_cli(NULL, ver_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "wls-wm-msg 0.22.0") != NULL);

    const char *v_alias[] = { "-V", NULL };
    rc = run_msg_cli(NULL, v_alias, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "wls-wm-msg 0.22.0") != NULL);

    const char *help_args[] = { "--help", NULL };
    rc = run_msg_cli(NULL, help_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "Usage: wls-wm-msg") != NULL);

    const char *missing_s[] = { "-s", NULL };
    rc = run_msg_cli(NULL, missing_s, out, sizeof(out));
    assert(rc == 1);

    /* 2. get-state exits 0 and includes outputs[] + locked + scale + scratchpad_count */
    const char *st_args[] = { "get-state", NULL };
    rc = run_msg_cli(sock_path, st_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "\"type\":\"state\"") != NULL);
    assert(strstr(out, "\"locked\":false") != NULL);
    assert(strstr(out, "\"scratchpad_count\":0") != NULL);
    assert(strstr(out, "\"scale\":1.25") != NULL);
    assert(strstr(out, "\"outputs\":[{\"name\":\"eDP-1\",\"active\":true,\"active_workspace\":0") != NULL);
    assert(strstr(out, "{\"name\":\"DP-1\",\"active\":false,\"active_workspace\":1,\"scale\":1.00,\"width\":2560,\"height\":1440,\"x\":1536,\"y\":0}") != NULL);

    /* 2b. get-windows exports sticky and scratchpad flags */
    const char *win_args[] = { "get-windows", NULL };
    rc = run_msg_cli(sock_path, win_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "\"sticky\":false") != NULL);
    assert(strstr(out, "\"sticky\":true") != NULL);
    assert(strstr(out, "\"scratchpad\":false") != NULL);

    /* 3. get-diagnostics exits 0 with exact schema */
    const char *dg_args[] = { "get-diagnostics", NULL };
    rc = run_msg_cli(sock_path, dg_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "\"ok\":true") != NULL);
    assert(strstr(out, "\"vulkan_device_lost\":0") != NULL);
    assert(strstr(out, "\"flip_timeouts\":3") != NULL);
    assert(strstr(out, "\"views\":2") != NULL);
    assert(strstr(out, "\"locked\":false") != NULL);

    /* 4. Valid action exits 0 with {"ok":true} */
    const char *ok_args[] = { "action", "focus-column", "0", NULL };
    rc = run_msg_cli(sock_path, ok_args, out, sizeof(out));
    assert(rc == 0);
    assert(strstr(out, "\"ok\":true") != NULL);

    /* 5. Disallowed / unknown action exits 2 with {"ok":false} */
    const char *bad_args[] = { "action", "spawn", "sh", NULL };
    rc = run_msg_cli(sock_path, bad_args, out, sizeof(out));
    assert(rc == 2);
    assert(strstr(out, "\"ok\":false") != NULL);

    const char *unk_args[] = { "not-a-command", NULL };
    rc = run_msg_cli(sock_path, unk_args, out, sizeof(out));
    assert(rc == 2);
    assert(strstr(out, "\"ok\":false") != NULL);

    /* 6. Wave 3 audit: newline smuggling in CLI args must be rejected with exit 1 */
    const char *smug_args[] = { "get-state\naction quit", NULL };
    rc = run_msg_cli(sock_path, smug_args, out, sizeof(out));
    assert(rc == 1);

    kill(srv_pid, SIGTERM);
    int srv_st = 0;
    while (waitpid(srv_pid, &srv_st, 0) < 0 && errno == EINTR) {}
    assert(WIFEXITED(srv_st) && WEXITSTATUS(srv_st) == 0);
    unlink(sock_path);

    printf("[PASS] real wls-wm-msg CLI wire test (get-state outputs[], get-diagnostics, ok:true=0, ok:false=2, newline-guard=1)\n");
    return 0;
}
