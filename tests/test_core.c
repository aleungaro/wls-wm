#include "server.h"

#include <assert.h>
#include <libdrm/drm_mode.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

/* Minimal stubs for overlay.c and cursor.c unit tests */
static uint32_t g_last_overlay_w = 0;
static uint32_t g_last_overlay_h = 0;

bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height) {
    (void)vk; (void)rgba_pixels;
    g_last_overlay_w = width;
    g_last_overlay_h = height;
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

void swm_schedule_redraw(struct swm_server *s) {
    (void)s;
}

void swm_seat_leave_lock_surface(struct swm_server *s) { (void)s; }
void swm_seat_sync_lock_focus(struct swm_server *s, bool locked) { (void)s; (void)locked; }
void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view) { (void)s; (void)view; }
bool swm_seat_client_has_keyboard_focus(struct swm_server *s, struct wl_client *c) { (void)s; (void)c; return false; }
bool swm_seat_client_has_pointer_focus(struct swm_server *s, struct wl_client *c) { (void)s; (void)c; return false; }
struct wl_resource *swm_seat_active_ptr_surface_res(struct swm_server *s) { (void)s; return NULL; }
struct swm_surface *swm_seat_surface_at(struct swm_server *s, double x, double y,
                                        double *out_sx, double *out_sy) {
    (void)s; (void)x; (void)y; (void)out_sx; (void)out_sy;
    return NULL;
}
void swm_seat_clear_pointer_focus(struct swm_server *s) { (void)s; }
void swm_popups_dismiss_all(struct swm_server *s) { (void)s; }
void swm_configure_all_views(struct swm_server *s) { (void)s; }
const char *swm_output_resource_name(struct wl_resource *output_res) {
    (void)output_res; return "nested";
}
bool swm_output_resource_is_primary(struct wl_resource *output_res) {
    (void)output_res; return true;
}
int swm_output_resource_head_idx(const struct swm_server *s, struct wl_resource *output_res) {
    (void)s; (void)output_res; return 0;
}

static void test_spring_critically_damped(void) {
    struct swm_spring s;
    swm_spring_init(&s, 0.0, 800.0, 1.0, 0.05);
    swm_spring_set_target(&s, 640.0);
    assert(s.active);

    double prev = s.pos;
    int steps = 0;
    while (swm_spring_step(&s, 1.0 / 120.0) && steps < 500) {
        assert(s.pos >= prev - 1e-6);
        assert(s.pos <= 640.0 + 1e-4);
        prev = s.pos;
        steps++;
    }
    assert(!s.active);
    assert(fabs(s.pos - 640.0) < 1e-6);
    assert(steps > 5 && steps < 200);
    printf("[PASS] spring critically damped (settled in %d ticks @ 120Hz)\n", steps);
}

static void test_spring_velocity_handoff(void) {
    struct swm_spring s;
    swm_spring_init(&s, 0.0, 800.0, 1.0, 0.05);
    swm_spring_set_target(&s, 1000.0);
    for (int i = 0; i < 6; i++) {
        swm_spring_step(&s, 1.0 / 120.0);
    }
    double mid_vel = s.vel;
    assert(mid_vel > 100.0);

    swm_spring_set_target(&s, 200.0);
    assert(fabs(s.vel - mid_vel) < 1e-9);
    int steps = 0;
    while (swm_spring_step(&s, 1.0 / 120.0) && steps < 500) {
        steps++;
    }
    assert(!s.active);
    assert(fabs(s.pos - 200.0) < 1e-6);
    printf("[PASS] spring velocity handoff & retargeting (%d ticks)\n", steps);
}

static void test_fractional_pixel_snapping(void) {
    const double scales[] = { 1.0, 1.25, 1.5, 1.75, 2.0 };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
        double sc = scales[i];
        struct swm_layout l;
        swm_layout_init(&l, 1440.0, 900.0, sc);

        struct swm_view v1 = {0}, v2 = {0}, v3 = {0};
        swm_layout_add_view(&l, &v1);
        swm_layout_add_view(&l, &v2);
        swm_layout_add_view(&l, &v3);

        struct swm_view *vs[3] = { &v1, &v2, &v3 };
        for (int j = 0; j < 3; j++) {
            double px_x = vs[j]->x * sc;
            double px_w = vs[j]->w * sc;
            double px_y = vs[j]->y * sc;
            double px_h = vs[j]->h * sc;
            assert(fabs(px_x - round(px_x)) < 1e-6);
            assert(fabs(px_w - round(px_w)) < 1e-6);
            assert(fabs(px_y - round(px_y)) < 1e-6);
            assert(fabs(px_h - round(px_h)) < 1e-6);
        }

        swm_layout_finish(&l);
    }
    printf("[PASS] fractional physical pixel grid snapping (1.0x..2.0x)\n");
}

static void test_scrollable_strip_and_big_screen_ergonomics(void) {
    /* Simulate a 3440x1440 ultrawide monitor */
    struct swm_layout l;
    swm_layout_init(&l, 3440.0, 1440.0, 1.0);

    struct swm_view v1 = {0}, v2 = {0}, v3 = {0};
    swm_layout_add_view(&l, &v1);
    double v1_w_initial = v1.w;
    double v1_h_initial = v1.h;

    /* Dynamic workspace invariant: adding view to ws 0 spawns trailing empty ws 1 */
    assert(l.workspace_count == 2);

    /* Explicit center-column centers even a single column dead-center on ultrawide */
    swm_layout_center_column(&l);
    double expected_cx = swm_snap_px(v1.x + (v1.w - 3440.0) * 0.5, 1.0);
    assert(fabs(l.active_ws->cam_x.target - expected_cx) < 1e-6);

    /* Spatial constancy: opening v2 and v3 never shrinks v1 */
    swm_layout_add_view(&l, &v2);
    swm_layout_add_view(&l, &v3);
    assert(l.active_ws->column_count == 3);
    assert(fabs(v1.w - v1_w_initial) < 1e-6);
    assert(fabs(v1.h - v1_h_initial) < 1e-6);
    assert(swm_layout_focused_view(&l) == &v3);

    /* Focus left twice -> back to v1 */
    swm_layout_focus_dir(&l, -1);
    assert(swm_layout_focused_view(&l) == &v2);
    swm_layout_focus_dir(&l, -1);
    assert(swm_layout_focused_view(&l) == &v1);

    /* Cycle width preset (50% -> 67% -> 100% -> 33%) */
    swm_layout_cycle_width(&l);
    assert(v1.w > v1_w_initial);
    swm_layout_cycle_width(&l);
    swm_layout_cycle_width(&l);
    assert(v1.w < v1_w_initial); /* 33% ultrawide 3-column mode */

    /* Column stacking: consume v2 into v1's column, navigate vertically, then expel */
    swm_layout_consume_window(&l);
    assert(l.active_ws->column_count == 2);
    assert(v1.column == v2.column);
    assert(v1.column->view_count == 2);
    assert(v2.y > v1.y);

    swm_layout_focus_vert(&l, 1); /* down inside column -> v2 */
    assert(swm_layout_focused_view(&l) == &v2);
    swm_layout_expel_window(&l); /* expel v2 back to its own column */
    assert(l.active_ws->column_count == 3);
    assert(v2.column != v1.column);

    /* Minimap hold window must NOT trigger redundant redraws once spring settles */
    swm_spring_snap(&l.active_ws->cam_x, 0.0);
    swm_spring_snap(&l.cam_y, 0.0);
    swm_spring_snap(&l.overview_zoom, 1.0);
    l.minimap_alpha = 1.0;
    uint64_t t0 = 1000000000ULL;
    l.last_scroll_ns = t0;
    int next_ms = -1;
    bool changed = swm_layout_tick(&l, 1.0 / 120.0, t0 + 100000000ULL, &next_ms);
    assert(!changed);
    assert(next_ms == 400);
    changed = swm_layout_tick(&l, 0.1, t0 + 600000000ULL, &next_ms);
    assert(changed);
    assert(l.minimap_alpha < 1.0);

    swm_layout_finish(&l);
    printf("[PASS] ultrawide strip, center-column, 33%% presets, stacking, minimap hold\n");
}

static void test_workspaces_and_scale_overview(void) {
    struct swm_layout l;
    swm_layout_init(&l, 1280.0, 720.0, 1.0);

    struct swm_view v1 = {0}, v2 = {0};
    swm_layout_add_view(&l, &v1);
    assert(l.workspace_count == 2);
    assert(l.active_ws->index == 0);

    /* Switch down to empty ws 1 and open v2 -> spawns trailing empty ws 2 */
    swm_layout_switch_workspace(&l, 1);
    assert(l.active_ws->index == 1);
    swm_layout_add_view(&l, &v2);
    assert(l.workspace_count == 3);
    assert(fabs(l.cam_y.target - 720.0) < 1e-6);

    /* Throw v2 up to ws 0 -> ws 1 becomes empty and is pruned when we arrive on ws 0 */
    swm_layout_move_to_workspace(&l, -1);
    assert(l.active_ws->index == 0);
    assert(l.active_ws->column_count == 2);
    assert(l.workspace_count == 2); /* ws 0 (2 cols) + trailing empty ws 1 */

    /* Move v2 back down to ws 1 and test Scale Overview hit-testing across workspaces */
    swm_layout_move_to_workspace(&l, 1);
    assert(l.active_ws->index == 1);
    swm_spring_snap(&l.cam_y, 720.0);
    swm_spring_snap(&l.active_ws->cam_x, 0.0);

    swm_layout_toggle_overview(&l);
    assert(l.overview_active);
    swm_spring_snap(&l.overview_zoom, l.overview_zoom.target); /* 0.48 */

    /* While active on ws 1, ws 0 is directly above center in Overview -> click it! */
    double zoom = l.overview_zoom.pos;
    double click_x = 640.0 + ((v1.x + v1.w * 0.5) - 640.0) * zoom;
    double click_y = 360.0 + ((v1.y + v1.h * 0.5 - 720.0) - 360.0) * zoom;
    struct swm_view *hit = swm_layout_view_at(&l, click_x, click_y, NULL, NULL);
    assert(hit == &v1);

    swm_layout_focus_view(&l, hit);
    assert(l.active_ws->index == 0);
    assert(swm_layout_focused_view(&l) == &v1);

    /* Regression test (ASan): removing the last view on an INACTIVE workspace must
     * prune that workspace safely with zero use-after-free! */
    swm_layout_remove_view(&l, &v2);
    assert(l.active_ws->index == 0);
    assert(l.workspace_count == 2); /* ws 0 (v1) + trailing empty ws 1 */

    swm_layout_finish(&l);
    printf("[PASS] 2D dynamic workspaces, throw, pruning, Scale Overview, inactive-ws close\n");
}

static void test_config_parser(void) {
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.bind_count > 0);
    assert(cfg.edge_bind_count == 1);
    assert(cfg.width_preset_count == 4);

    assert(swm_config_load_file(&cfg, "config.conf"));
    assert(cfg.mod_mask == SWM_MOD_ALT);
    assert(cfg.center_mode == SWM_CENTER_ON_OVERFLOW);
    assert(cfg.edge_dwell_ms == 220);
    assert(swm_config_match_edge(&cfg, SWM_EDGE_TOP_LEFT)->action == SWM_ACT_TOGGLE_OVERVIEW);

    const struct swm_keybind *b = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_Tab);
    assert(b && b->action == SWM_ACT_TOGGLE_OVERVIEW);
    b = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_c);
    assert(b && b->action == SWM_ACT_CENTER_COLUMN);
    b = swm_config_match_bind(&cfg, SWM_MOD_ALT | SWM_MOD_SHIFT, XKB_KEY_H);
    assert(b && b->action == SWM_ACT_MOVE_LEFT);

    /* Test custom px widths, center_mode = always, edge bindings, and transactional rollback */
    const char *good_path = "/tmp/wls_wm_test_good.conf";
    const char *bad_path = "/tmp/wls_wm_test_bad.conf";

    FILE *fg = fopen(good_path, "w");
    assert(fg);
    fprintf(fg,
            "resolution = 2560x1440@144\n"
            "scale = 1.5\n"
            "mod = super\n"
            "center_mode = always\n"
            "widths = 960px, 50%%, 100%%\n"
            "edge_dwell_ms = 150\n"
            "edge = right, focus-right\n"
            "rule = app_id:mpv, floating=true, sticky=true, width=640px, height=360px\n"
            "rule = app_id:alacritty, width=960px, center=true\n"
            "bind = Mod+Ctrl+t, spawn foot --title test\n"
            "bind = Mod+q, close\n");
    fclose(fg);

    assert(swm_config_load_file(&cfg, good_path));
    assert(cfg.output_w == 2560 && cfg.output_h == 1440 && cfg.output_hz == 144);
    assert(fabs(cfg.output_scale - 1.5) < 1e-6);
    assert(cfg.mod_mask == SWM_MOD_SUPER);
    assert(cfg.center_mode == SWM_CENTER_ALWAYS);
    assert(cfg.width_preset_count == 3);
    assert(cfg.width_presets[0].is_px && fabs(cfg.width_presets[0].value - 960.0) < 1e-6);
    assert(cfg.edge_dwell_ms == 150);
    assert(cfg.rule_count == 2);
    assert(swm_config_match_edge(&cfg, SWM_EDGE_RIGHT)->action == SWM_ACT_FOCUS_RIGHT);

    const struct swm_window_rule *r_mpv = swm_config_match_rule(&cfg, "mpv", "video.mkv");
    assert(r_mpv && r_mpv->floating && r_mpv->sticky && r_mpv->has_width && r_mpv->width.is_px);

    FILE *fb = fopen(bad_path, "w");
    assert(fb);
    fprintf(fb, "resolution = 100x50\n");
    fclose(fb);

    assert(!swm_config_load_file(&cfg, bad_path));
    assert(cfg.output_w == 2560);
    assert(cfg.bind_count == 2);
    assert(cfg.center_mode == SWM_CENTER_ALWAYS);

    unlink(good_path);
    unlink(bad_path);
    swm_config_free(&cfg);

    /* XDG_CONFIG_HOME auto-bootstrap on first run */
    const char *xdg_tmp = "/tmp/wls_wm_xdg_test";
    const char *xdg_dir = "/tmp/wls_wm_xdg_test/wls-wm";
    const char *xdg_file = "/tmp/wls_wm_xdg_test/wls-wm/config.conf";
    unlink(xdg_file);
    rmdir(xdg_dir);
    rmdir(xdg_tmp);

    setenv("XDG_CONFIG_HOME", xdg_tmp, 1);
    unsetenv("WLS_WM_CONFIG");
    unsetenv("SCROLLWM_CONFIG");
    assert(swm_config_load_auto(&cfg, NULL));
    assert(access(xdg_file, R_OK) == 0);
    assert(cfg.path && strcmp(cfg.path, xdg_file) == 0);
    assert(cfg.bind_count == 56);
    assert(cfg.output_res_auto == true);
    assert(cfg.edge_bind_count == 1);
    assert(cfg.rule_count == 2);
    /* First-run config conditionally starts wls-topbar only if installed in PATH */
    assert(cfg.autostart_count == 1);
    assert(strstr(cfg.autostart[0], "command -v wls-topbar") != NULL);
    assert(cfg.binds[0].arg && strcmp(cfg.binds[0].arg, "wls-term") == 0);

    unlink(xdg_file);
    rmdir(xdg_dir);
    rmdir(xdg_tmp);
    swm_config_free(&cfg);
    printf("[PASS] v0.3 config parser (resolution@Hz, scale, Remember rules, edges, XDG)\n");
}

static void test_floating_sticky_rules_and_struts(void) {
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, "config.conf"));

    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);
    swm_layout_apply_config(&l, &cfg);

    /* Simulate a 32px top wlr-layer-shell bar (Waybar shelf) */
    l.strut_top = 32.0;

    struct swm_view v_term = { .app_id = "alacritty", .title = "shell" };
    swm_layout_add_view(&l, &v_term);
    swm_layout_apply_view_rules(&l, &cfg, &v_term);
    assert(!v_term.floating);
    /* Tiled view must sit cleanly below top strut + outer_margin */
    assert(fabs(v_term.y - (32.0 + l.outer_margin)) < 1e-6);

    /* Open mpv: Remember rule automatically floats & pins it as sticky PiP */
    struct swm_view v_mpv = { .app_id = "mpv", .title = "demo.mp4" };
    swm_layout_add_view(&l, &v_mpv);
    swm_layout_apply_view_rules(&l, &cfg, &v_mpv);
    assert(v_mpv.floating && v_mpv.sticky);
    assert(fabs(v_mpv.w - 640.0) < 1e-6 && fabs(v_mpv.h - 360.0) < 1e-6);

    /* Hit-test over PiP hits mpv even over tiled column */
    struct swm_view *hit = swm_layout_view_at(&l, v_mpv.x + 20.0, v_mpv.y + 20.0, NULL, NULL);
    assert(hit == &v_mpv);

    /* Switch to workspace 1: sticky mpv MUST remain visible! */
    swm_layout_switch_workspace(&l, 1);
    assert(l.active_ws->index == 1);
    assert(swm_layout_is_view_visible(&l, &v_mpv));

    /* Toggle floating back to tiled on workspace 1 */
    swm_layout_focus_view(&l, &v_mpv);
    swm_layout_toggle_floating(&l);
    assert(!v_mpv.floating && !v_mpv.sticky && v_mpv.column != NULL);
    assert(l.active_ws->column_count == 1);

    swm_layout_finish(&l);
    swm_config_free(&cfg);
    printf("[PASS] Remember rules, floating/sticky PiP, z-order hit-test, shelf struts\n");
}

static void test_maximize_fullscreen_and_resize(void) {
    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);

    struct swm_view v1 = { .app_id = "alacritty" };
    struct swm_view v2 = { .app_id = "foot" };
    swm_layout_add_view(&l, &v1);
    swm_layout_add_view(&l, &v2);

    double usable_w = 1920.0 - 2.0 * l.outer_margin;
    double orig_w = v2.w;
    assert(orig_w < usable_w - 10.0);

    /* Maximize tiled column to 100% usable width, then restore exact prior width */
    swm_layout_maximize_column(&l);
    assert(v2.column->maximized);
    assert(fabs(v2.w - usable_w) < 1e-6);

    swm_layout_maximize_column(&l);
    assert(!v2.column->maximized);
    assert(fabs(v2.w - orig_w) < 1e-6);

    /* Incremental resize grow & shrink on tiled column */
    swm_layout_resize_focused(&l, 100.0, 0.0);
    assert(fabs(v2.w - (orig_w + 100.0)) < 1e-6);
    swm_layout_resize_focused(&l, -200.0, 0.0);
    assert(fabs(v2.w - (orig_w - 100.0)) < 1e-6);

    /* Fullscreen covers entire output (0,0,1920,1080) and captures hit-testing */
    v1.mapped = true;
    v2.mapped = true;
    swm_layout_toggle_fullscreen(&l);
    assert(v2.fullscreen);
    assert(swm_layout_fullscreen_view(&l) == &v2);
    assert(fabs(v2.x) < 1e-6 && fabs(v2.y) < 1e-6 &&
           fabs(v2.w - 1920.0) < 1e-6 && fabs(v2.h - 1080.0) < 1e-6);
    assert(swm_layout_view_at(&l, 5.0, 5.0, NULL, NULL) == &v2);
    /* P3 audit fix: occluded background views must report non-visible for frame throttling */
    assert(swm_layout_is_view_visible(&l, &v2));
    assert(!swm_layout_is_view_visible(&l, &v1));

    swm_layout_toggle_fullscreen(&l);
    assert(!v2.fullscreen && swm_layout_fullscreen_view(&l) == NULL);
    assert(swm_layout_is_view_visible(&l, &v1));

    /* Floating window maximize/restore and 2D resize */
    swm_layout_toggle_floating(&l);
    assert(v2.floating);
    double fw0 = v2.w, fh0 = v2.h;
    swm_layout_maximize_column(&l);
    assert(v2.float_maximized && fabs(v2.w - usable_w) < 1e-6);
    swm_layout_maximize_column(&l);
    assert(!v2.float_maximized && fabs(v2.w - fw0) < 1e-6 && fabs(v2.h - fh0) < 1e-6);

    swm_layout_resize_focused(&l, 80.0, 60.0);
    assert(fabs(v2.w - (fw0 + 80.0)) < 1e-6 && fabs(v2.h - (fh0 + 60.0)) < 1e-6);

    swm_layout_finish(&l);
    printf("[PASS] maximize, fullscreen, incremental & floating 2D resize\n");
}

static void test_remember_rule_workspace_uaf_regression(void) {
    /* S1 audit regression: rule targeting an empty non-last workspace must not UAF */
    const char *p = "/tmp/wls_wm_s1_rule_test.conf";
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(f, "rule = app_id:target, workspace=1\n");
    fclose(f);

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, p));

    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);
    swm_layout_apply_config(&l, &cfg);

    /* Create view on ws 0, switch to ws 1, add & move to ws 2 so ws 1 is empty between 0 and 2 */
    struct swm_view v0 = { .app_id = "alacritty" };
    swm_layout_add_view(&l, &v0);
    swm_layout_switch_workspace(&l, 1); /* ws 1 */
    struct swm_view v2 = { .app_id = "foot" };
    swm_layout_add_view(&l, &v2);
    swm_layout_move_to_workspace(&l, 1); /* moves v2 -> ws 2; ws 1 pruned */
    swm_layout_switch_workspace(&l, -1); /* back to ws 0 */

    /* Now open 'target' on ws 0 whose rule routes it to workspace 1 (not last!) */
    struct swm_view vt = { .app_id = "target", .title = "routed" };
    swm_layout_add_view(&l, &vt);
    swm_layout_apply_view_rules(&l, &cfg, &vt);
    assert(vt.column != NULL && vt.column->ws == l.active_ws);
    assert(l.active_ws->index == 1);

    swm_layout_finish(&l);
    swm_config_free(&cfg);
    unlink(p);
    printf("[PASS] S1 Remember-rule workspace routing UAF regression (ASan)\n");
}

static void test_v04_drm_config_and_mod_auto(void) {
    const char *p = "/tmp/wls_wm_v04_cfg.conf";
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(f,
            "backend        = drm\n"
            "output         = DP-1\n"
            "resolution     = 3840x2160@120\n"
            "scale          = 1.5\n"
            "vrr            = on\n"
            "direct_scanout = true\n"
            "mod            = auto\n"
            "natural_scroll = true\n"
            "tap_to_click   = false\n"
            "accel_speed    = 0.25\n"
            "bind = Mod+Return, spawn alacritty\n");
    fclose(f);

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, p));
    assert(cfg.backend_pref == SWM_BACKEND_DRM);
    assert(cfg.output_name && strcmp(cfg.output_name, "DP-1") == 0);
    assert(cfg.output_w == 3840 && cfg.output_h == 2160 && cfg.output_hz == 120);
    assert(cfg.vrr_mode == SWM_VRR_ON);
    assert(cfg.direct_scanout);
    assert(cfg.mod_auto);
    assert(cfg.natural_scroll && !cfg.tap_to_click && fabs(cfg.accel_speed - 0.25) < 1e-6);

    /* mod = auto resolves to Super on DRM/KMS and Alt when nested */
    swm_config_resolve_mod(&cfg, true);
    assert(cfg.mod_mask == SWM_MOD_SUPER);
    const struct swm_keybind *b = swm_config_match_bind(&cfg, SWM_MOD_SUPER, XKB_KEY_Return);
    assert(b && b->action == SWM_ACT_SPAWN);
    assert(swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_Return) == NULL);

    /* Composite mod = super+ctrl (e.g. macOS keyd Cmd+Ctrl layer) */
    const char *p2 = "/tmp/wls_wm_mod_combo.conf";
    FILE *f2 = fopen(p2, "w");
    assert(f2);
    fprintf(f2,
            "mod = super+ctrl\n"
            "bind = Mod+Return, spawn alacritty\n"
            "bind = Mod+Shift+e, quit\n");
    fclose(f2);
    assert(swm_config_load_file(&cfg, p2));
    swm_config_resolve_mod(&cfg, true);
    assert(cfg.mod_mask == (SWM_MOD_SUPER | SWM_MOD_CTRL));
    assert(swm_config_match_bind(&cfg, SWM_MOD_SUPER | SWM_MOD_CTRL, XKB_KEY_Return) != NULL);
    assert(swm_config_match_bind(&cfg, SWM_MOD_SUPER | SWM_MOD_CTRL | SWM_MOD_SHIFT, XKB_KEY_e) != NULL);
    assert(swm_config_match_bind(&cfg, SWM_MOD_SUPER, XKB_KEY_Return) == NULL);
    unlink(p2);

    /* Validate dedicated TTY, MacBook, and Nested configs */
    assert(swm_config_load_file(&cfg, "config.tty.conf"));
    assert(cfg.backend_pref == SWM_BACKEND_DRM);
    assert(cfg.mod_mask == SWM_MOD_SUPER);
    assert(cfg.autostart_count == 2);
    assert(strstr(cfg.autostart[1], "swayidle") != NULL);
    assert(strstr(cfg.autostart[1], "before-sleep") != NULL);
    assert(swm_config_load_file(&cfg, "config.macbook.conf"));
    assert(cfg.backend_pref == SWM_BACKEND_DRM);
    assert(cfg.mod_mask == (SWM_MOD_SUPER | SWM_MOD_CTRL));
    assert(fabs(cfg.output_scale - 2.0) < 1e-6);
    assert(cfg.autostart_count == 2);
    assert(swm_config_load_file(&cfg, "config.nested.conf"));
    assert(cfg.backend_pref == SWM_BACKEND_NESTED);
    assert(cfg.mod_mask == SWM_MOD_ALT);
    assert(cfg.autostart_count == 1);

    swm_config_free(&cfg);
    unlink(p);
    printf("[PASS] v0.4 DRM/KMS config (backend, output, vrr, direct_scanout, libinput, mod=auto)\n");
}

static bool test_ipc_action_cb(struct swm_server *s, const char *act, const char *arg) {
    if (strcmp(act, "focus-column") == 0 && arg) {
        return swm_layout_focus_column(&s->layout, atoi(arg));
    }
    if (strcmp(act, "focus-workspace") == 0 && arg) {
        return swm_layout_focus_workspace(&s->layout, atoi(arg));
    }
    return false;
}

static void test_v05_ipc_socket_and_json(void) {
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.0);

    struct swm_view v0 = { .app_id = "alacritty", .title = "shell \"1\" \\ \n\x01" };
    struct swm_view v1 = { .app_id = "firefox",   .title = "Docs" };
    swm_layout_add_view(&s.layout, &v0);
    swm_layout_add_view(&s.layout, &v1);

    /* JSON escaping & truncation safety on tiny buffer */
    char tiny[24];
    swm_ipc_format_state(&s, tiny, sizeof(tiny));
    assert(strlen(tiny) < sizeof(tiny));

    /* Live Unix domain socket server with 0600 permissions */
    const char *sock_path = "/tmp/wls_wm_ipc_test.sock";
    unlink(sock_path);
    assert(swm_ipc_init(&s, sock_path, test_ipc_action_cb));

    struct stat st;
    assert(stat(sock_path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    /* Connect subscriber client */
    int sub_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(sub_fd >= 0);
    assert(connect(sub_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(write(sub_fd, "subscribe\n", 10) == 10);

    /* Connect command client */
    int cmd_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(cmd_fd >= 0);
    assert(connect(cmd_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(write(cmd_fd, "get-state\n", 10) == 10);

    for (int i = 0; i < 4; i++) {
        wl_event_loop_dispatch(s.loop, 10);
    }

    char buf[4096];
    ssize_t n = read(cmd_fd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "\"app_id\":\"firefox\"") != NULL);
    assert(strstr(buf, "\"columns\":2") != NULL);
    assert(strstr(buf, "\"focused_column\":1") != NULL);

    /* Drain initial subscribe snapshot */
    n = read(sub_fd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "\"focused_column\":1") != NULL);

    /* Disallowed raw spawn over IPC must be rejected */
    assert(write(cmd_fd, "action spawn sh\n", 16) == 16);
    wl_event_loop_dispatch(s.loop, 10);
    n = read(cmd_fd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "\"ok\":false") != NULL);

    /* Valid action focus-column 0 updates state & pushes live event to subscriber */
    assert(write(cmd_fd, "action focus-column 0\n", 22) == 22);
    for (int i = 0; i < 4; i++) {
        wl_event_loop_dispatch(s.loop, 10);
    }
    n = read(cmd_fd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "\"ok\":true") != NULL);

    n = read(sub_fd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "\"focused_column\":0") != NULL);
    assert(strstr(buf, "shell \\\"1\\\" \\\\ \\n\\u0001") != NULL);

    /* Direct focus-workspace helper */
    assert(swm_layout_focus_workspace(&s.layout, 1));
    assert(s.layout.active_ws->index == 1);
    assert(swm_layout_focus_workspace(&s.layout, 0));
    assert(s.layout.active_ws->index == 0);

    close(cmd_fd);
    close(sub_fd);
    swm_ipc_finish(&s);
    assert(access(sock_path, F_OK) != 0); /* Socket cleanly unlinked */
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    wl_display_destroy(s.display);
    printf("[PASS] v0.5 Unix socket IPC (0600, JSON escape, subscribe stream, focus-column/ws)\n");
}

static void test_overlay_truncation_safety(void) {
    struct swm_keybind b = {
        .mods = SWM_MOD_SUPER | SWM_MOD_ALT | SWM_MOD_CTRL | SWM_MOD_SHIFT,
        .sym = XKB_KEY_Return,
        .action = SWM_ACT_SPAWN,
        .arg = "alacritty --working-directory /tmp",
    };
    char tiny_key[8];
    char tiny_act[10];
    swm_overlay_format_bind(&b, tiny_key, sizeof(tiny_key), tiny_act, sizeof(tiny_act));
    assert(strlen(tiny_key) < sizeof(tiny_key));
    assert(strlen(tiny_act) < sizeof(tiny_act));
    printf("[PASS] overlay formatting truncation safety (tiny buffers under ASan)\n");
}

static void test_v06_csd_pointer_geometry_offset(void) {
    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);

    struct swm_view v = {
        .mapped = true,
        .has_geom = true,
        .geom_x = 20,
        .geom_y = 24,
        .geom_w = 948,
        .geom_h = 1056,
    };
    swm_layout_add_view(&l, &v);
    swm_layout_recompute(&l);

    /* Clicking top-left of tile (v.x, v.y) must report surface-local (geom_x, geom_y) */
    double sx = -1.0, sy = -1.0;
    struct swm_view *hit = swm_layout_view_at(&l, v.x + 10.0, v.y + 15.0, &sx, &sy);
    assert(hit == &v);
    assert(fabs(sx - 30.0) < 1e-6);
    assert(fabs(sy - 39.0) < 1e-6);

    /* Same check for fullscreen view */
    swm_layout_set_fullscreen(&l, &v, true);
    hit = swm_layout_view_at(&l, 5.0, 6.0, &sx, &sy);
    assert(hit == &v);
    assert(fabs(sx - 25.0) < 1e-6);
    assert(fabs(sy - 30.0) < 1e-6);

    swm_layout_remove_view(&l, &v);
    swm_layout_finish(&l);
    printf("[PASS] v0.6 CSD window_geometry surface-local pointer alignment\n");
}

static void test_v061_audit_regressions(void) {
    /* S4: swm_surface_has_role detects unassigned xdg_surface_bound */
    struct swm_surface surf;
    memset(&surf, 0, sizeof(surf));
    assert(!swm_surface_has_role(&surf));
    surf.xdg_surface_bound = true;
    assert(swm_surface_has_role(&surf));

    /* S6: pathological 2KB control-char title must not truncate IPC JSON closing tokens */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.0);

    char evil_title[2049];
    memset(evil_title, '\x01', 2048);
    evil_title[2048] = '\0';

    struct swm_view v = {
        .mapped = true,
        .app_id = "evil-app",
        .title = evil_title,
    };
    swm_layout_add_view(&s.layout, &v);
    swm_layout_recompute(&s.layout);

    char json[8192];
    size_t len = swm_ipc_format_state(&s, json, sizeof(json));
    assert(len > 32 && len < sizeof(json));
    assert(strstr(json, "\"workspaces\":[") != NULL);
    assert(len >= 3 && strcmp(json + len - 3, "]}\n") == 0);

    swm_layout_remove_view(&s.layout, &v);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    printf("[PASS] v0.6.1 audit regressions (S4 role guard, S6 IPC JSON title cap)\n");
}

static void test_v062_audit_regressions(void) {
    /* SS11: swm_config_reload with cfg.path == NULL must not leak under ASan/LSan */
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.path == NULL);
    unsetenv("WLS_WM_CONFIG");
    unsetenv("SCROLLWM_CONFIG");
    unsetenv("XDG_CONFIG_HOME");
    setenv("HOME", "/nonexistent_wls_wm_home_test", 1);
    assert(swm_config_reload(&cfg));
    assert(swm_config_reload(&cfg));
    assert(cfg.autostart_count == 0);
    swm_config_free(&cfg);

    /* GP13: cached fullscreen_view tracks set/unset, workspace switch, and view removal */
    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);
    struct swm_view v1 = { .mapped = true };
    struct swm_view v2 = { .mapped = true };
    swm_layout_add_view(&l, &v1);
    assert(swm_layout_fullscreen_view(&l) == NULL);

    swm_layout_set_fullscreen(&l, &v1, true);
    assert(swm_layout_fullscreen_view(&l) == &v1);
    assert(swm_layout_is_view_visible(&l, &v1));

    /* Switch to workspace 1: ws 0's tiled fullscreen view must not bleed into ws 1 */
    swm_layout_switch_workspace(&l, 1);
    assert(swm_layout_fullscreen_view(&l) == NULL);
    swm_layout_add_view(&l, &v2);
    assert(swm_layout_is_view_visible(&l, &v2));

    /* Switch back to workspace 0: cached fullscreen_view restores to v1 */
    swm_layout_switch_workspace(&l, -1);
    assert(swm_layout_fullscreen_view(&l) == &v1);

    /* Removing fullscreen view clears cache immediately */
    swm_layout_remove_view(&l, &v1);
    assert(swm_layout_fullscreen_view(&l) == NULL);

    /* GP16: inactive workspace cam_x spring keeps swm_layout_tick reporting animating=true */
    swm_spring_snap(&l.cam_y, 0.0);
    swm_spring_snap(&l.overview_zoom, 1.0);
    l.minimap_alpha = 0.0;
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l.workspaces, link) {
        swm_spring_snap(&ws->cam_x, 0.0);
    }
    struct swm_workspace *inactive_ws = wl_container_of(l.workspaces.prev, inactive_ws, link);
    if (inactive_ws == l.active_ws && l.workspace_count > 1) {
        inactive_ws = wl_container_of(l.workspaces.next, inactive_ws, link);
    }
    swm_spring_set_target(&inactive_ws->cam_x, 300.0);
    int next_ms = 0;
    bool anim = swm_layout_tick(&l, 1.0 / 60.0, swm_now_ns(), &next_ms);
    assert(anim);
    assert(next_ms > 0);

    swm_layout_remove_view(&l, &v2);
    swm_layout_finish(&l);
    printf("[PASS] v0.6.2 audit regressions (SS5, SS11 reload leak, GP13 fs cache, GP16 anim)\n");
}

static void test_cursor_shapes_and_shm(void) {
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.layout.scale = 2.0;
    s.layout.viewport_w = 1920.0;
    s.layout.viewport_h = 1080.0;

    swm_cursor_init(&s);
    assert(s.cursor_mode == SWM_CURSOR_SHAPE);
    assert(s.cursor_shape == 1 /* default */);
    assert(s.cursor_phys_hot_x == 0 && s.cursor_phys_hot_y == 0);
    assert(s.cursor_pixels[0] == 0xFF10141Cu); /* top-left arrow outline */

    /* Switch to pointing hand (WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER = 4) */
    uint32_t arrow_px[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE];
    memcpy(arrow_px, s.cursor_pixels, sizeof(arrow_px));
    swm_cursor_set_shape(&s, 4);
    assert(s.cursor_mode == SWM_CURSOR_SHAPE);
    assert(s.cursor_shape == 4);
    assert(s.cursor_phys_hot_x == 10 && s.cursor_phys_hot_y == 0); /* 5 * 2 */
    assert(memcmp(arrow_px, s.cursor_pixels, sizeof(arrow_px)) != 0);

    /* Switch to text I-beam (9) */
    swm_cursor_set_shape(&s, 9);
    assert(s.cursor_phys_hot_x == 14 && s.cursor_phys_hot_y == 14); /* 7 * 2 */

    /* Hide cursor */
    swm_cursor_hide(&s);
    assert(s.cursor_mode == SWM_CURSOR_HIDDEN);
    assert(s.cursor_pixels[0] == 0);

    /* Client SHM cursor upload with XRGB8888 alpha fill + bounds clipping */
    uint32_t shm_buf[4 * 4];
    for (int i = 0; i < 16; i++) shm_buf[i] = 0x00112233u;
    s.cursor_mode = SWM_CURSOR_SURFACE;
    s.cursor_hotspot_x = 2;
    s.cursor_hotspot_y = 3;
    swm_cursor_upload_shm(&s, shm_buf, 4, 4, 4 * 4, WL_SHM_FORMAT_XRGB8888, 1);
    assert(s.cursor_pixels[0] == 0xFF112233u);
    assert(s.cursor_phys_hot_x == 4 && s.cursor_phys_hot_y == 6);

    printf("[PASS] cursor shapes (default/hand/text/hide) and SHM cursor upload\n");
}

static void test_v082_hardening_invariants(void) {
    /* 1. Cursor SHM overflow, dimension bounds, buffer_scale clamp, and int64 hotspot clamping */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.layout.scale = 2.0;
    s.layout.viewport_w = 1920.0;
    s.layout.viewport_h = 1080.0;
    wl_list_init(&s.idle_notifications);
    wl_list_init(&s.idle_inhibitors);
    wl_list_init(&s.activation_tokens);

    swm_cursor_init(&s);
    uint32_t shm_buf[4 * 4];
    for (int i = 0; i < 16; i++) shm_buf[i] = 0x00AABBCCu;

    /* Extreme positive hotspot + extreme buffer_scale must clamp to SWM_CURSOR_SIZE - 1 without UB */
    s.cursor_mode = SWM_CURSOR_SURFACE;
    s.cursor_hotspot_x = INT32_MAX;
    s.cursor_hotspot_y = INT32_MAX;
    swm_cursor_upload_shm(&s, shm_buf, 4, 4, 16, WL_SHM_FORMAT_XRGB8888, INT32_MAX);
    assert(s.cursor_phys_hot_x == SWM_CURSOR_SIZE - 1);
    assert(s.cursor_phys_hot_y == SWM_CURSOR_SIZE - 1);
    assert(s.cursor_pixels[0] == 0xFFAABBCCu);

    /* Extreme negative hotspot must clamp to 0 without UB */
    s.cursor_hotspot_x = INT32_MIN;
    s.cursor_hotspot_y = INT32_MIN;
    swm_cursor_upload_shm(&s, shm_buf, 4, 4, 16, WL_SHM_FORMAT_XRGB8888, 16);
    assert(s.cursor_phys_hot_x == 0);
    assert(s.cursor_phys_hot_y == 0);

    /* Oversized width (> SWM_MAX_BUFFER_DIM) and signed width*4 overflow must be rejected */
    s.cursor_dirty = false;
    swm_cursor_upload_shm(&s, shm_buf, SWM_MAX_BUFFER_DIM + 1, 4, (SWM_MAX_BUFFER_DIM + 1) * 4,
                          WL_SHM_FORMAT_ARGB8888, 1);
    assert(!s.cursor_dirty);
    swm_cursor_upload_shm(&s, shm_buf, (INT32_MAX / 4) + 10, 4, 16,
                          WL_SHM_FORMAT_ARGB8888, 1);
    assert(!s.cursor_dirty);
    swm_cursor_upload_shm(&s, shm_buf, 4, 4, -16, WL_SHM_FORMAT_ARGB8888, 1);
    assert(!s.cursor_dirty);

    /* Unchanged swm_cursor_set_surface must early-return without marking cursor_dirty */
    struct swm_surface surf;
    memset(&surf, 0, sizeof(surf));
    surf.buffer_scale = 1;
    surf.has_buffer = true;
    swm_cursor_set_surface(&s, &surf, 5, 7);
    s.cursor_dirty = false;
    swm_cursor_set_surface(&s, &surf, 5, 7);
    assert(!s.cursor_dirty);

    /* Hotspot-only change on same surface must update phys hotspot safely */
    swm_cursor_set_surface(&s, &surf, INT32_MAX, -10);
    assert(s.cursor_dirty);
    assert(s.cursor_phys_hot_x == SWM_CURSOR_SIZE - 1);
    assert(s.cursor_phys_hot_y == 0);

    /* 2. Idle-inhibit re-arm floor prevents 1 kHz wakeup storm on timeout=0 */
    assert(swm_idle_inhibited_rearm_ms(0) == 5000);
    assert(swm_idle_inhibited_rearm_ms(1) == 5000);
    assert(swm_idle_inhibited_rearm_ms(4999) == 5000);
    assert(swm_idle_inhibited_rearm_ms(5000) == 5000);
    assert(swm_idle_inhibited_rearm_ms(60000) == 60000);
    assert(swm_idle_inhibited_rearm_ms(UINT32_MAX) == INT_MAX);

    /* 3. Session lock invariants: inhibited=false while locked, active lock surface NULL when unlocked */
    s.session_lock_active = false;
    assert(swm_lock_active_surface(&s) == NULL);
    assert(!swm_lock_surface_mapped(&s));
    s.session_lock_active = true;
    assert(!swm_idle_is_inhibited(&s));
    assert(swm_lock_active_surface(&s) == NULL);
    assert(!swm_lock_surface_mapped(&s));

    printf("[PASS] v0.8.2 hardening invariants (cursor overflow/bounds, idle-inhibit floor, lock state)\n");
}

static void test_v090_input_config_and_ipc(void) {
    /* 1. XKB & repeat_rate/repeat_delay defaults + parsing + clamping */
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.xkb_layout == NULL && cfg.xkb_variant == NULL && cfg.xkb_options == NULL);
    assert(cfg.repeat_rate == 35 && cfg.repeat_delay == 250);

    const char *cfg_path = "/tmp/wls_wm_v090_cfg.conf";
    FILE *f = fopen(cfg_path, "w");
    assert(f != NULL);
    fprintf(f,
            "xkb_layout   = us,br\n"
            "xkb_variant  = intl,\n"
            "xkb_options  = grp:alt_shift_toggle\n"
            "repeat_rate  = 500\n"
            "repeat_delay = 10\n"
            "bind = Mod+1, focus-workspace 0\n"
            "bind = Mod+2, focus-workspace 2\n"
            "bind = Mod+Shift+2, move-to-workspace 2\n"
            "bind = Mod+Alt+3, focus-column 3\n");
    fclose(f);

    assert(swm_config_load_file(&cfg, cfg_path));
    assert(cfg.xkb_layout && strcmp(cfg.xkb_layout, "us,br") == 0);
    assert(cfg.xkb_variant && strcmp(cfg.xkb_variant, "intl,") == 0);
    assert(cfg.xkb_options && strcmp(cfg.xkb_options, "grp:alt_shift_toggle") == 0);
    assert(cfg.repeat_rate == 200);  /* clamped from 500 -> 200 */
    assert(cfg.repeat_delay == 50);  /* clamped from 10 -> 50 */

    const struct swm_keybind *b_ws = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_2);
    assert(b_ws && b_ws->action == SWM_ACT_FOCUS_WORKSPACE && b_ws->arg && strcmp(b_ws->arg, "2") == 0);
    const struct swm_keybind *b_mv = swm_config_match_bind(&cfg, SWM_MOD_ALT | SWM_MOD_SHIFT, XKB_KEY_2);
    assert(b_mv && b_mv->action == SWM_ACT_MOVE_TO_WORKSPACE && b_mv->arg && strcmp(b_mv->arg, "2") == 0);
    const struct swm_keybind *b_col = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_3);
    assert(b_col && b_col->action == SWM_ACT_FOCUS_COLUMN && b_col->arg && strcmp(b_col->arg, "3") == 0);

    /* Reject missing / invalid workspace index */
    const char *bad_path = "/tmp/wls_wm_v090_bad.conf";
    f = fopen(bad_path, "w");
    assert(f != NULL);
    fprintf(f, "bind = Mod+1, focus-workspace\n");
    fclose(f);
    assert(!swm_config_load_file(&cfg, bad_path));
    unlink(bad_path);

    /* 2. Direct move-to-workspace + IPC kb_layout + get-windows */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.config = cfg;
    memset(&cfg, 0, sizeof(cfg));
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.0);

    struct swm_view v1 = { .mapped = true, .app_id = "foot", .title = "term \"1\"" };
    struct swm_view v2 = { .mapped = true, .app_id = "mpv", .title = "video" };
    swm_layout_add_view(&s.layout, &v1);
    swm_layout_add_floating(&s.layout, &v2, 640.0, 360.0, false);
    swm_layout_recompute(&s.layout);

    /* State JSON includes kb_layout for active group (0 -> "us", 1 -> "br") */
    char state[4096];
    s.mods_group = 0;
    swm_ipc_format_state(&s, state, sizeof(state));
    assert(strstr(state, "\"kb_layout\":\"us\"") != NULL);
    s.mods_group = 1;
    swm_ipc_format_state(&s, state, sizeof(state));
    assert(strstr(state, "\"kb_layout\":\"br\"") != NULL);

    /* Move focused floating view v2 directly to workspace 1 (ws 0 stays occupied by v1) */
    assert(swm_layout_move_to_workspace_index(&s.layout, 1));
    assert(s.layout.active_ws->index == 1);
    assert(v2.float_ws == s.layout.active_ws);

    /* IPC get-windows formatting */
    char wins[4096];
    size_t wlen = swm_ipc_format_windows(&s, wins, sizeof(wins));
    assert(wlen > 10 && wins[0] == '[' && strcmp(wins + wlen - 2, "]\n") == 0);
    assert(strstr(wins, "\"app_id\":\"foot\"") != NULL);
    assert(strstr(wins, "\"title\":\"term \\\"1\\\"\"") != NULL);
    assert(strstr(wins, "\"app_id\":\"mpv\"") != NULL);
    assert(strstr(wins, "\"floating\":true") != NULL);
    assert(strstr(wins, "\"ws\":1,\"col\":-1") != NULL);

    /* Truncation safety on tiny buffer: still produces valid closed JSON array */
    char tiny[32];
    size_t tlen = swm_ipc_format_windows(&s, tiny, sizeof(tiny));
    assert(tlen == 3 && strcmp(tiny, "[]\n") == 0);

    /* Live Unix socket get-windows round-trip */
    struct wl_display *dpy = wl_display_create();
    assert(dpy != NULL);
    s.display = dpy;
    s.loop = wl_display_get_event_loop(dpy);
    const char *sock_path = "/tmp/wls_wm_v090_ipc_test.sock";
    assert(swm_ipc_init(&s, sock_path, NULL));

    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(cfd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    assert(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    wl_event_loop_dispatch(s.loop, 0);

    const char *req = "get-windows\n";
    assert(write(cfd, req, strlen(req)) == (ssize_t)strlen(req));
    wl_event_loop_dispatch(s.loop, 0);

    char resp[4096] = { 0 };
    ssize_t rn = read(cfd, resp, sizeof(resp) - 1);
    assert(rn > 10 && resp[0] == '[' && strstr(resp, "\"app_id\":\"foot\"") != NULL);
    close(cfd);

    swm_ipc_finish(&s);
    wl_display_destroy(dpy);
    swm_layout_remove_view(&s.layout, &v1);
    swm_layout_remove_view(&s.layout, &v2);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    unlink(cfg_path);

    printf("[PASS] v0.9.0 XKB/repeat config, direct ws/col binds, IPC kb_layout & get-windows\n");
}

static void test_v0100_screencopy_and_dnd(void) {
    /* 1. Screencopy region clamping & fractional scaling */
    uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
    assert(swm_screencopy_clamp_region(100, 50, 400, 300, 1.0, 1920, 1080, &rx, &ry, &rw, &rh));
    assert(rx == 100 && ry == 50 && rw == 400 && rh == 300);

    /* Fractional scale 1.5x */
    assert(swm_screencopy_clamp_region(100, 200, 400, 200, 1.5, 2880, 1620, &rx, &ry, &rw, &rh));
    assert(rx == 150 && ry == 300 && rw == 600 && rh == 300);

    /* Partial out-of-bounds clamping (negative origin + overflow right/bottom) */
    assert(swm_screencopy_clamp_region(-20, -10, 100, 60, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(rx == 0 && ry == 0 && rw == 80 && rh == 50);

    assert(swm_screencopy_clamp_region(1200, 700, 200, 100, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(rx == 1200 && ry == 700 && rw == 80 && rh == 20);

    /* Completely out-of-bounds or degenerate regions fail cleanly */
    assert(!swm_screencopy_clamp_region(1280, 0, 100, 100, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(!swm_screencopy_clamp_region(-100, 0, 50, 50, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(!swm_screencopy_clamp_region(0, 0, 0, 100, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(!swm_screencopy_clamp_region(0, 0, 100, -10, 1.0, 1280, 720, &rx, &ry, &rw, &rh));
    assert(!swm_screencopy_clamp_region(0, 0, 100, 100, 0.0, 1280, 720, &rx, &ry, &rw, &rh));

    /* 2. Screencopy wl_shm buffer validation */
    assert(swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 640, 480, 640 * 4, 640, 480));
    assert(swm_screencopy_validate_buffer(WL_SHM_FORMAT_ARGB8888, 640, 480, 640 * 4 + 64, 640, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_RGB565, 640, 480, 640 * 4, 640, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 639, 480, 640 * 4, 640, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 640, 479, 640 * 4, 640, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 640, 480, 640 * 4 - 4, 640, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 0, 480, 0, 0, 480));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_XRGB8888, 9000, 100, 9000 * 4, 9000, 100));

    /* 3. DnD action negotiation */
    const uint32_t ACT_NONE = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    const uint32_t ACT_COPY = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    const uint32_t ACT_MOVE = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    const uint32_t ACT_ASK  = WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;

    assert(swm_dnd_choose_action(ACT_COPY | ACT_MOVE, ACT_COPY | ACT_MOVE, ACT_MOVE) == ACT_MOVE);
    assert(swm_dnd_choose_action(ACT_COPY | ACT_MOVE, ACT_COPY | ACT_MOVE, ACT_COPY) == ACT_COPY);
    assert(swm_dnd_choose_action(ACT_COPY | ACT_MOVE, ACT_MOVE, ACT_COPY) == ACT_MOVE);
    assert(swm_dnd_choose_action(ACT_COPY | ACT_ASK, ACT_ASK, ACT_NONE) == ACT_ASK);
    assert(swm_dnd_choose_action(ACT_COPY, ACT_MOVE, ACT_MOVE) == ACT_NONE);
    assert(swm_dnd_choose_action(ACT_COPY | ACT_MOVE, ACT_COPY | ACT_MOVE, ACT_COPY | ACT_MOVE) == ACT_COPY);

    /* 4. DnD state lifecycle & destroy guards (zero UAF) */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    wl_list_init(&s.data_devices);
    wl_list_init(&s.primary_devices);

    struct swm_surface origin = { 0 };
    struct swm_surface icon = { 0 };
    struct swm_surface target = { 0 };

    assert(!swm_dnd_is_active(&s));
    s.dnd_origin = &origin;
    s.dnd_icon = &icon;
    s.dnd_focus_surface = &target;
    s.dnd_accepted = true;
    s.dnd_action = ACT_COPY;
    assert(swm_dnd_is_active(&s));

    /* Destroying icon clears icon without cancelling drag */
    swm_dnd_on_surface_destroy(&s, &icon);
    assert(s.dnd_icon == NULL);
    assert(swm_dnd_is_active(&s));

    /* Destroying target clears focus/acceptance/action without cancelling drag */
    swm_dnd_on_surface_destroy(&s, &target);
    assert(s.dnd_focus_surface == NULL);
    assert(!s.dnd_accepted && s.dnd_action == ACT_NONE);
    assert(swm_dnd_is_active(&s));

    /* Destroying origin cancels drag cleanly */
    swm_dnd_on_surface_destroy(&s, &origin);
    assert(!swm_dnd_is_active(&s));
    assert(s.dnd_origin == NULL && s.dnd_source == NULL);

    /* Session lock mid-drag cancels cleanly on drop */
    s.dnd_origin = &origin;
    s.dnd_focus_surface = &target;
    s.dnd_accepted = true;
    s.session_lock_active = true;
    swm_dnd_drop(&s);
    assert(!swm_dnd_is_active(&s));
    assert(s.dnd_focus_surface == NULL && !s.dnd_accepted);

    printf("[PASS] v0.10.0 screencopy clamping/validation & DnD negotiation/cleanup\n");
}

static const char *mock_drm_get_output_name(struct swm_backend *b) {
    (void)b;
    return "HDMI-A-1";
}

static void test_v0110_external_display_and_scale(void) {
    /* 1. output-scale & switch-output config parsing */
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);

    const char *cfg_path = "/tmp/wls_wm_v0110_cfg.conf";
    FILE *f = fopen(cfg_path, "w");
    assert(f != NULL);
    fprintf(f,
            "bind = Mod+F2, output-scale 1.5\n"
            "bind = Mod+F3, output-scale 0.25\n"
            "bind = Mod+F4, switch-output\n"
            "bind = Mod+F5, switch-output DP-1\n");
    fclose(f);

    assert(swm_config_load_file(&cfg, cfg_path));
    swm_config_resolve_mod(&cfg, false);

    const struct swm_keybind *b_sc1 = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_F2);
    assert(b_sc1 && b_sc1->action == SWM_ACT_OUTPUT_SCALE &&
           b_sc1->arg && strcmp(b_sc1->arg, "1.5") == 0);

    const struct swm_keybind *b_sc2 = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_F3);
    assert(b_sc2 && b_sc2->action == SWM_ACT_OUTPUT_SCALE &&
           b_sc2->arg && strcmp(b_sc2->arg, "0.25") == 0);

    const struct swm_keybind *b_sw1 = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_F4);
    assert(b_sw1 && b_sw1->action == SWM_ACT_SWITCH_OUTPUT && b_sw1->arg == NULL);

    const struct swm_keybind *b_sw2 = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_F5);
    assert(b_sw2 && b_sw2->action == SWM_ACT_SWITCH_OUTPUT &&
           b_sw2->arg && strcmp(b_sw2->arg, "DP-1") == 0);

    /* Reject invalid output-scale and switch-output syntax */
    const char *bad_path = "/tmp/wls_wm_v0110_bad.conf";
    const char *bad_cases[] = {
        "bind = Mod+F6, output-scale\n",
        "bind = Mod+F7, output-scale abc\n",
        "bind = Mod+F8, output-scale -1.0\n",
        "bind = Mod+F9, switch-output DP 1\n",
    };
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        f = fopen(bad_path, "w");
        assert(f != NULL);
        fputs(bad_cases[i], f);
        fclose(f);
        assert(!swm_config_load_file(&cfg, bad_path));
    }
    unlink(bad_path);
    unlink(cfg_path);
    swm_config_free(&cfg);

    /* 2. DRM connector name formatting */
    char cname[32];
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_eDP, 1, cname, sizeof(cname)) == 5);
    assert(strcmp(cname, "eDP-1") == 0);
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_DisplayPort, 1, cname, sizeof(cname)) == 4);
    assert(strcmp(cname, "DP-1") == 0);
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_HDMIA, 1, cname, sizeof(cname)) == 8);
    assert(strcmp(cname, "HDMI-A-1") == 0);
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_USB, 1, cname, sizeof(cname)) == 5);
    assert(strcmp(cname, "USB-1") == 0);
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_VGA, 2, cname, sizeof(cname)) == 5);
    assert(strcmp(cname, "VGA-2") == 0);
    assert(swm_drm_format_connector_name(999, 3, cname, sizeof(cname)) == 9);
    assert(strcmp(cname, "Unknown-3") == 0);

    /* Truncation safety on tiny buffer */
    char tiny[5];
    assert(swm_drm_format_connector_name(DRM_MODE_CONNECTOR_HDMIA, 1, tiny, sizeof(tiny)) == 4);
    assert(strcmp(tiny, "HDMI") == 0);

    /* 3. IPC state JSON includes output name + cursor re-rasterization on scale change */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.0);

    char state[4096];
    swm_ipc_format_state(&s, state, sizeof(state));
    assert(strstr(state, "\"output\":{\"name\":\"nested\"") != NULL);

    struct swm_backend_ops mock_ops;
    memset(&mock_ops, 0, sizeof(mock_ops));
    mock_ops.get_output_name = mock_drm_get_output_name;
    struct swm_backend mock_be = { .ops = &mock_ops, .server = &s, .is_drm = true };
    s.backend = &mock_be;

    swm_ipc_format_state(&s, state, sizeof(state));
    assert(strstr(state, "\"output\":{\"name\":\"HDMI-A-1\"") != NULL);
    assert(strstr(state, "\"drm\":true") != NULL);

    /* Cursor re-rasterizes at new scale */
    swm_cursor_init(&s);
    swm_cursor_set_shape(&s, 9 /* TEXT, hot=(7,7) */);
    assert(s.cursor_phys_hot_x == 7 && s.cursor_phys_hot_y == 7);
    s.cursor_dirty = false;
    s.layout.scale = 2.0;
    swm_cursor_on_scale_change(&s);
    assert(s.cursor_dirty);
    assert(s.cursor_phys_hot_x == 14 && s.cursor_phys_hot_y == 14);

    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);

    printf("[PASS] v0.11.0 output-scale/switch-output config, DRM connector names & IPC output name\n");
}

static int g_test_frame_timer_fires = 0;

static int on_test_frame_timer(void *data) {
    struct swm_server *s = data;
    s->frame_timer_armed = false;
    g_test_frame_timer_fires++;
    return 0;
}

static void test_v0130_idle_wake_and_parent_view(void) {
    /* 1. Regression: deferred redraw during DPMS off / VT switch must arm frame_timer on wake */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    s.config.output_hz = 60;
    s.frame_timer = wl_event_loop_add_timer(s.loop, on_test_frame_timer, &s);
    assert(s.frame_timer != NULL);

    struct swm_backend mock_be;
    memset(&mock_be, 0, sizeof(mock_be));
    mock_be.server = &s;
    mock_be.is_drm = true;
    mock_be.present_deferred = true; /* Simulates DPMS off / inactive VT */
    s.backend = &mock_be;

    g_test_frame_timer_fires = 0;

    /* Client commits while display is off: needs_redraw latches true, timer stays disarmed */
    swm_pacing_schedule_redraw(&s);
    assert(s.needs_redraw);
    assert(!s.frame_timer_armed);

    /* Display wakes (present_deferred cleared) and calls swm_schedule_redraw again:
     * MUST arm frame_timer even though needs_redraw was already true! */
    mock_be.present_deferred = false;
    swm_pacing_schedule_redraw(&s);
    assert(s.needs_redraw);
    assert(s.frame_timer_armed);

    wl_event_loop_dispatch(s.loop, 50);
    assert(g_test_frame_timer_fires == 1);
    assert(!s.frame_timer_armed);

    /* Same regression check for frame_done_pending latched while deferred */
    s.needs_redraw = false;
    s.frame_done_pending = false;
    mock_be.present_deferred = true;
    swm_pacing_schedule_frame_done_only(&s);
    assert(s.frame_done_pending);
    assert(!s.frame_timer_armed);

    mock_be.present_deferred = false;
    swm_pacing_schedule_frame_done_only(&s);
    assert(s.frame_timer_armed);

    wl_event_loop_dispatch(s.loop, 50);
    assert(g_test_frame_timer_fires == 2);
    assert(!s.frame_timer_armed);

    wl_event_source_remove(s.frame_timer);
    wl_display_destroy(s.display);

    /* 2. Modal dialog parenting: auto-float centered over parent_view, clamped, & UAF-safe cleanup */
    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);
    l.strut_top = 32.0;

    struct swm_view parent = { .mapped = true, .app_id = "firefox", .title = "Main" };
    swm_layout_add_view(&l, &parent);
    swm_spring_snap(&l.active_ws->cam_x, 0.0);
    swm_spring_snap(&l.cam_y, 0.0);

    struct swm_view child = { .mapped = true, .app_id = "firefox", .title = "Save File",
                              .parent_view = &parent };
    swm_layout_add_floating_over_parent(&l, &child, 400.0, 300.0);
    assert(child.floating && !child.sticky);
    assert(fabs(child.w - 400.0) < 1e-6 && fabs(child.h - 300.0) < 1e-6);
    double expected_cx = swm_snap_px(parent.x + (parent.w - child.w) * 0.5, 1.0);
    double expected_cy = swm_snap_px(parent.y + (parent.h - child.h) * 0.5, 1.0);
    assert(fabs(child.x - expected_cx) < 1e-6);
    assert(fabs(child.y - expected_cy) < 1e-6);

    /* Viewport clamping when parent is partially off-screen to the left */
    swm_spring_snap(&l.active_ws->cam_x, parent.x + parent.w);
    struct swm_view child2 = { .mapped = true, .app_id = "firefox", .title = "Alert",
                               .parent_view = &parent };
    swm_layout_add_floating_over_parent(&l, &child2, 320.0, 200.0);
    assert(child2.floating);
    assert(child2.x >= l.strut_left - 1e-6);
    assert(child2.y >= l.strut_top - 1e-6);
    assert(child2.x + child2.w <= l.viewport_w + 1e-6);
    assert(child2.y + child2.h <= l.viewport_h + 1e-6);

    /* Removing parent MUST clear parent_view on all children (no dangling pointer / UAF) */
    swm_layout_remove_view(&l, &parent);
    assert(child.parent_view == NULL);
    assert(child2.parent_view == NULL);

    swm_layout_remove_view(&l, &child);
    swm_layout_remove_view(&l, &child2);
    swm_layout_finish(&l);

    printf("[PASS] v0.13.0 frame_timer_armed idle-wake regression & parent_view float/cleanup\n");
}

static void test_v0140_p0_protocols(void) {
    /* 1. Screencopy overlay_cursor alpha-blending & bounds clipping */
    uint32_t fb[16 * 16];
    for (int i = 0; i < 16 * 16; i++) fb[i] = 0xFF102030u;

    uint32_t cur[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE];
    memset(cur, 0, sizeof(cur));
    cur[0] = 0xFFFFFFFFu;                   /* opaque white at (0,0) */
    cur[1] = 0x80800000u;                   /* ~50% premul red at (1,0) */
    cur[SWM_CURSOR_SIZE + 0] = 0x00000000u; /* transparent at (0,1) */

    /* Blend inside capture region (cap_x=100, cap_y=200, 16x16), cursor at (104, 205) */
    swm_screencopy_blend_cursor(fb, 16u * 4u, 100u, 200u, 16u, 16u, cur, 104, 205);
    assert(fb[5 * 16 + 4] == 0xFFFFFFFFu); /* opaque overwrites */
    assert(fb[6 * 16 + 4] == 0xFF102030u); /* transparent preserves bg */
    uint32_t blended = fb[5 * 16 + 5];
    assert(((blended >> 24) & 0xFFu) == 0xFFu);
    assert(((blended >> 16) & 0xFFu) > 0x80u); /* red increased */
    assert(((blended >> 8) & 0xFFu) < 0x20u);  /* green attenuated */

    /* Partial clip at negative top-left offset: cur_x=99 -> rel_x=-1, so cx=1 lands at dx=0 */
    for (int i = 0; i < 16 * 16; i++) fb[i] = 0xFF000000u;
    swm_screencopy_blend_cursor(fb, 16u * 4u, 100u, 200u, 16u, 16u, cur, 99, 200);
    assert(((fb[0] >> 16) & 0xFFu) == 0x80u); /* cx=1 blended onto dx=0 without OOB */

    /* Completely out-of-bounds cursor must be a clean no-op */
    for (int i = 0; i < 16 * 16; i++) fb[i] = 0xFF112233u;
    swm_screencopy_blend_cursor(fb, 16u * 4u, 100u, 200u, 16u, 16u, cur, 500, 500);
    swm_screencopy_blend_cursor(fb, 16u * 4u, 100u, 200u, 16u, 16u, cur, 0, 0);
    for (int i = 0; i < 16 * 16; i++) assert(fb[i] == 0xFF112233u);

    /* 2. Data-control MIME validation & session-lock gating */
    assert(swm_data_mime_valid("text/plain;charset=utf-8"));
    assert(!swm_data_mime_valid(NULL));
    assert(!swm_data_mime_valid(""));
    char max_mime[129];
    memset(max_mime, 'a', 128);
    max_mime[128] = '\0';
    assert(swm_data_mime_valid(max_mime));
    char over_mime[130];
    memset(over_mime, 'a', 129);
    over_mime[129] = '\0';
    assert(!swm_data_mime_valid(over_mime));

    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);

    assert(swm_data_device_init(&s));
    assert(s.data_control_global != NULL);
    assert(swm_protocols_ext_init(&s));
    assert(s.pointer_gestures_global != NULL);
    assert(swm_text_input_init(&s));
    assert(s.text_input_global != NULL);
    assert(s.input_method_global != NULL);

    /* Session lock must block data-control delivery */
    assert(swm_data_control_can_deliver(&s));
    s.session_lock_active = true;
    assert(!swm_data_control_can_deliver(&s));
    assert(!swm_data_control_can_deliver(NULL));
    swm_data_control_on_lock_change(&s, true);
    s.session_lock_active = false;
    assert(swm_data_control_can_deliver(&s));

    /* Screencopy pending helpers safe on empty list */
    swm_screencopy_flush_pending(&s);
    swm_screencopy_fail_all(&s);

    /* 3. Text-input / IME focus & session-lock state transitions */
    struct swm_surface dummy_surf;
    memset(&dummy_surf, 0, sizeof(dummy_surf));
    assert(!swm_text_input_has_active_im(&s));
    assert(!swm_text_input_is_enabled(&s));

    swm_text_input_set_focus(&s, &dummy_surf);
    assert(s.text_input_focus == &dummy_surf);

    /* Lock immediately clears text-input focus and refuses focus while locked */
    s.session_lock_active = true;
    swm_text_input_on_lock_change(&s, true);
    assert(s.text_input_focus == NULL);
    swm_text_input_set_focus(&s, &dummy_surf);
    assert(s.text_input_focus == NULL);

    /* Unlock restores ability to focus; surface destroy clears focus cleanly */
    s.session_lock_active = false;
    swm_text_input_set_focus(&s, &dummy_surf);
    assert(s.text_input_focus == &dummy_surf);
    swm_text_input_on_surface_destroy(&s, &dummy_surf);
    assert(s.text_input_focus == NULL);

    wl_display_destroy(s.display);
    printf("[PASS] v0.14.0 screencopy cursor overlay, data-control lock/MIME, pointer gestures & IME\n");
}

static void test_v0141_security_and_perf_hardening(void) {
    /* 1. SWM_MAX_SCREENCOPY_PENDING queue cap */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    wl_list_init(&s.screencopy_pending);

    assert(!swm_screencopy_can_queue(NULL));
    assert(swm_screencopy_can_queue(&s));

    struct wl_list dummy_nodes[SWM_MAX_SCREENCOPY_PENDING];
    for (int i = 0; i < SWM_MAX_SCREENCOPY_PENDING; i++) {
        assert(swm_screencopy_can_queue(&s));
        wl_list_insert(s.screencopy_pending.prev, &dummy_nodes[i]);
    }
    assert(!swm_screencopy_can_queue(&s));
    wl_list_remove(&dummy_nodes[SWM_MAX_SCREENCOPY_PENDING - 1]);
    assert(swm_screencopy_can_queue(&s));

    /* 2. text-input surrounding_cursor / surrounding_anchor clamping */
    assert(swm_text_input_clamp_offset(-10, 100) == 0u);
    assert(swm_text_input_clamp_offset(0, 100) == 0u);
    assert(swm_text_input_clamp_offset(42, 100) == 42u);
    assert(swm_text_input_clamp_offset(100, 100) == 100u);
    assert(swm_text_input_clamp_offset(101, 100) == 100u);
    assert(swm_text_input_clamp_offset(50000, 4096) == 4096u);
    assert(swm_text_input_clamp_offset(10, 0) == 0u);

    printf("[PASS] v0.14.1 screencopy pending cap & text-input surrounding offset clamping\n");
}

static void test_v0160_ergonomics_polish(void) {
    /* 1. Config defaults & parsing for focus_follows_mouse, colors, and new actions */
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.focus_follows_mouse == false);
    assert(cfg.background_color == 0x14171Eu);
    assert(cfg.focus_ring_color == 0x7FC8FFu);
    swm_config_free(&cfg);

    const char *good_path = "/tmp/wls_wm_v0160_cfg.conf";
    FILE *f = fopen(good_path, "w");
    assert(f != NULL);
    fprintf(f,
            "focus_follows_mouse = true\n"
            "background_color = #1E2028 # inline comment\n"
            "focus_ring_color = #FF8800\n"
            "xkb_layout = us,br\n"
            "bind = Mod+space, switch-kb-layout\n"
            "bind = Mod+grave, focus-previous\n"
            "bind = Mod+minus, toggle-scratchpad\n");
    fclose(f);

    memset(&cfg, 0, sizeof(cfg));
    assert(swm_config_load_file(&cfg, good_path));
    assert(cfg.focus_follows_mouse == true);
    assert(cfg.background_color == 0x1E2028u);
    assert(cfg.focus_ring_color == 0xFF8800u);
    assert(cfg.bind_count == 3);
    assert(cfg.binds[0].action == SWM_ACT_SWITCH_KB_LAYOUT);
    assert(cfg.binds[1].action == SWM_ACT_FOCUS_PREVIOUS);
    assert(cfg.binds[2].action == SWM_ACT_TOGGLE_SCRATCHPAD);

    /* Overlay formatting for new actions */
    char kbuf[32], abuf[64];
    swm_overlay_format_bind(&cfg.binds[0], kbuf, sizeof(kbuf), abuf, sizeof(abuf));
    assert(strstr(abuf, "keyboard layout") != NULL);
    swm_overlay_format_bind(&cfg.binds[1], kbuf, sizeof(kbuf), abuf, sizeof(abuf));
    assert(strstr(abuf, "previous") != NULL);
    swm_overlay_format_bind(&cfg.binds[2], kbuf, sizeof(kbuf), abuf, sizeof(abuf));
    assert(strstr(abuf, "scratchpad") != NULL);

    /* Invalid hex colors must be rejected */
    const char *bad_path = "/tmp/wls_wm_v0160_bad.conf";
    const char *bad_lines[] = {
        "background_color = #12345\n",
        "background_color = 112233\n",
        "focus_ring_color = #GGGGGG\n",
        "focus_follows_mouse = maybe\n",
    };
    for (size_t i = 0; i < sizeof(bad_lines) / sizeof(bad_lines[0]); i++) {
        f = fopen(bad_path, "w");
        assert(f != NULL);
        fputs(bad_lines[i], f);
        fclose(f);
        struct swm_config bad;
        memset(&bad, 0, sizeof(bad));
        assert(!swm_config_load_file(&bad, bad_path));
    }
    unlink(good_path);
    unlink(bad_path);

    /* 2. Multi-layout XKB switch-kb-layout & IPC kb_layout cycling */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.config = cfg;
    swm_layout_init(&s.layout, 1280.0, 720.0, 1.0);

    s.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(s.xkb_ctx != NULL);
    struct xkb_rule_names rnames = { .layout = "us,br" };
    s.xkb_keymap = xkb_keymap_new_from_names(s.xkb_ctx, &rnames, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(s.xkb_keymap != NULL);
    s.xkb_state = xkb_state_new(s.xkb_keymap);
    assert(s.xkb_state != NULL);
    xkb_layout_index_t nlayouts = xkb_keymap_num_layouts(s.xkb_keymap);
    assert(nlayouts == 2);

    char json[4096];
    swm_ipc_format_state(&s, json, sizeof(json));
    assert(strstr(json, "\"kb_layout\":\"us\"") != NULL);
    assert(strstr(json, "\"urgent\":false") != NULL);

    s.mods_group = (s.mods_group + 1u) % nlayouts;
    xkb_state_update_mask(s.xkb_state, 0, 0, 0, 0, 0, s.mods_group);
    swm_ipc_format_state(&s, json, sizeof(json));
    assert(strstr(json, "\"kb_layout\":\"br\"") != NULL);

    s.mods_group = (s.mods_group + 1u) % nlayouts;
    xkb_state_update_mask(s.xkb_state, 0, 0, 0, 0, 0, s.mods_group);
    swm_ipc_format_state(&s, json, sizeof(json));
    assert(strstr(json, "\"kb_layout\":\"us\"") != NULL);

    xkb_state_unref(s.xkb_state);
    xkb_keymap_unref(s.xkb_keymap);
    xkb_context_unref(s.xkb_ctx);

    /* 3. Urgent IPC flag, stable window id in get-windows, and focus-window lookup */
    struct swm_view v1 = { .id = 1, .mapped = true, .app_id = "term", .title = "Term 1" };
    struct swm_view v2 = { .id = 2, .mapped = true, .app_id = "browser", .title = "Docs" };
    struct swm_view v3 = { .id = 3, .mapped = true, .app_id = "chat", .title = "Chat" };
    swm_layout_add_view(&s.layout, &v1);
    swm_layout_add_view(&s.layout, &v2);
    swm_layout_switch_workspace(&s.layout, 1);
    swm_layout_add_view(&s.layout, &v3);
    assert(s.layout.active_ws->index == 1);

    /* Set urgent on unfocused view v1 on workspace 0 */
    v1.urgent = true;
    swm_ipc_format_state(&s, json, sizeof(json));
    assert(strstr(json, "\"urgent\":true") != NULL);

    char wjson[4096];
    swm_ipc_format_windows(&s, wjson, sizeof(wjson));
    assert(strstr(wjson, "\"id\":1") != NULL);
    assert(strstr(wjson, "\"id\":2") != NULL);
    assert(strstr(wjson, "\"id\":3") != NULL);
    assert(strstr(wjson, "\"urgent\":true") != NULL);
    assert(strstr(wjson, "\"urgent\":false") != NULL);

    /* focus-window lookup by stable id across workspaces */
    assert(swm_layout_find_view_by_id(&s.layout, 0) == NULL);
    assert(swm_layout_find_view_by_id(&s.layout, 999) == NULL);
    struct swm_view *found = swm_layout_find_view_by_id(&s.layout, 1);
    assert(found == &v1);
    swm_layout_focus_view(&s.layout, found);
    assert(s.layout.active_ws->index == 0);
    assert(swm_layout_focused_view(&s.layout) == &v1);

    v1.urgent = false;
    swm_ipc_format_state(&s, json, sizeof(json));
    assert(strstr(json, "\"urgent\":false") != NULL);

    /* 4. MRU focus-previous pointer tracking & scratchpad toggle */
    s.keyboard_focus = &v1;
    s.prev_keyboard_focus = &v3;
    assert(s.prev_keyboard_focus == &v3);
    swm_layout_focus_view(&s.layout, s.prev_keyboard_focus);
    assert(s.layout.active_ws->index == 1);
    assert(swm_layout_focused_view(&s.layout) == &v3);

    /* Scratchpad: promote v3 -> hidden floating sticky -> show -> hide -> remove clears */
    swm_layout_toggle_scratchpad(&s.layout);
    assert(s.layout.scratchpad_view == &v3);
    assert(v3.floating && v3.sticky && v3.scratchpad_hidden);
    assert(!swm_layout_is_view_visible(&s.layout, &v3));

    swm_layout_toggle_scratchpad(&s.layout);
    assert(!v3.scratchpad_hidden);
    assert(swm_layout_is_view_visible(&s.layout, &v3));
    assert(swm_layout_focused_view(&s.layout) == &v3);

    swm_layout_toggle_scratchpad(&s.layout);
    assert(v3.scratchpad_hidden);
    assert(!swm_layout_is_view_visible(&s.layout, &v3));

    swm_layout_remove_view(&s.layout, &v3);
    assert(s.layout.scratchpad_view == NULL);
    assert(!v3.scratchpad_hidden);
    swm_layout_remove_view(&s.layout, &v2);
    swm_layout_remove_view(&s.layout, &v1);

    /* 5. Per-output scale memory (up to 8 entries + LRU/oldest eviction + clamping) */
    double sc = 0.0;
    assert(!swm_output_scale_lookup(&s, "DP-1", &sc));
    swm_output_scale_remember(&s, "eDP-1", 2.0);
    swm_output_scale_remember(&s, "DP-1", 1.25);
    assert(swm_output_scale_lookup(&s, "eDP-1", &sc) && fabs(sc - 2.0) < 1e-6);
    assert(swm_output_scale_lookup(&s, "DP-1", &sc) && fabs(sc - 1.25) < 1e-6);

    /* Update existing connector scale */
    swm_output_scale_remember(&s, "DP-1", 1.5);
    assert(s.output_scale_count == 2);
    assert(swm_output_scale_lookup(&s, "DP-1", &sc) && fabs(sc - 1.5) < 1e-6);

    /* Clamping out-of-range scales */
    swm_output_scale_remember(&s, "HDMI-A-1", 9.0);
    assert(swm_output_scale_lookup(&s, "HDMI-A-1", &sc) && fabs(sc - 4.0) < 1e-6);

    /* Fill beyond SWM_MAX_OUTPUT_SCALES (8) and verify oldest ("eDP-1") is evicted */
    for (int i = 0; i < 6; i++) {
        char cname[32];
        snprintf(cname, sizeof(cname), "DP-%d", i + 2);
        swm_output_scale_remember(&s, cname, 1.0 + 0.1 * i);
    }
    assert(s.output_scale_count == SWM_MAX_OUTPUT_SCALES);
    assert(!swm_output_scale_lookup(&s, "eDP-1", &sc));
    assert(swm_output_scale_lookup(&s, "DP-7", &sc) && fabs(sc - 1.5) < 1e-6);

    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    printf("[PASS] v0.16.0 ergonomics (config, kb-layout, urgent, window id, scratchpad, scale memory)\n");
}

static void test_v0170_gpu_and_drm_optimizations(void) {
    /* 1. Version constant */
    assert(strcmp(SWM_VERSION, "0.22.0") == 0);

    /* 2. Opaque non-blending pipeline selection predicate */
    assert(swm_vk_use_opaque_pipeline(0u, true, 0.0f));
    assert(swm_vk_use_opaque_pipeline(0u, true, -1.0f));
    assert(!swm_vk_use_opaque_pipeline(0u, true, 8.0f));   /* rounded corners need alpha AA */
    assert(!swm_vk_use_opaque_pipeline(0u, false, 0.0f));  /* translucent surface needs blending */
    assert(!swm_vk_use_opaque_pipeline(1u, true, 0.0f));   /* SDF rects/rings use alpha blending */

    /* 3. Non-linear DRM scanout modifier requires VK_EXT_image_drm_format_modifier */
    const uint64_t mod_linear = 0ULL;
    const uint64_t mod_invalid = 0x00ffffffffffffffULL;
    const uint64_t mod_tiled_i915_x = 0x0100000000000001ULL;
    assert(swm_drm_scanout_modifier_supported(mod_linear, false));
    assert(swm_drm_scanout_modifier_supported(mod_linear, true));
    assert(swm_drm_scanout_modifier_supported(mod_invalid, false));
    assert(swm_drm_scanout_modifier_supported(mod_invalid, true));
    assert(!swm_drm_scanout_modifier_supported(mod_tiled_i915_x, false));
    assert(swm_drm_scanout_modifier_supported(mod_tiled_i915_x, true));

    /* 4. DRM submit sync predicate (safe sync default; explicit WLS_WM_SYNC_SUBMIT=0 opt-out) */
    assert(swm_vk_should_sync_drm_submit(false, NULL));
    assert(swm_vk_should_sync_drm_submit(false, "0"));
    assert(swm_vk_should_sync_drm_submit(true, NULL));
    assert(swm_vk_should_sync_drm_submit(true, ""));
    assert(!swm_vk_should_sync_drm_submit(true, "0"));
    assert(swm_vk_should_sync_drm_submit(true, "1"));

    printf("[PASS] v0.17.0 GPU & DRM optimizations (opaque pipeline, tiled modifier gate, async submit)\n");
}

static void test_v0172_input_hotplug_and_resume(void) {
    /* 1. Evdev filename validation */
    assert(swm_input_evdev_name_valid("event0"));
    assert(swm_input_evdev_name_valid("event10"));
    assert(swm_input_evdev_name_valid("event255"));
    assert(!swm_input_evdev_name_valid(NULL));
    assert(!swm_input_evdev_name_valid(""));
    assert(!swm_input_evdev_name_valid("."));
    assert(!swm_input_evdev_name_valid(".."));
    assert(!swm_input_evdev_name_valid("event"));
    assert(!swm_input_evdev_name_valid("event10a"));
    assert(!swm_input_evdev_name_valid("event10/.."));
    assert(!swm_input_evdev_name_valid("mice"));
    assert(!swm_input_evdev_name_valid("mouse0"));

    /* 2. Device node identity check across suspend/resume same-path re-enumeration */
    assert(swm_input_node_same(5, 1001, 3402, 5, 1001, 3402));
    assert(!swm_input_node_same(5, 1001, 3402, 5, 2002, 3402)); /* inode changed */
    assert(!swm_input_node_same(5, 1001, 3402, 5, 1001, 3403)); /* rdev changed */
    assert(!swm_input_node_same(5, 1001, 3402, 6, 1001, 3402)); /* st_dev changed */

    /* 3. Netlink uevent parsing for input add/remove/change and DRM hotplug */
    bool drm_hp = false;
    enum swm_uevent_input_action act = SWM_UEVENT_INPUT_NONE;
    char dev_path[280];

    const char ev_input_rm[] =
        "remove@/devices/pci0000:00/input/event10\0"
        "ACTION=remove\0"
        "SUBSYSTEM=input\0"
        "DEVNAME=input/event10\0";
    swm_input_uevent_parse(ev_input_rm, sizeof(ev_input_rm), &drm_hp, &act,
                           dev_path, sizeof(dev_path));
    assert(!drm_hp);
    assert(act == SWM_UEVENT_INPUT_REMOVE);
    assert(strcmp(dev_path, "/dev/input/event10") == 0);

    const char ev_input_add[] =
        "add@/devices/pci0000:00/input/event7\0"
        "ACTION=add\0"
        "SUBSYSTEM=input\0"
        "DEVNAME=input/event7\0";
    swm_input_uevent_parse(ev_input_add, sizeof(ev_input_add), &drm_hp, &act,
                           dev_path, sizeof(dev_path));
    assert(!drm_hp);
    assert(act == SWM_UEVENT_INPUT_ADD);
    assert(strcmp(dev_path, "/dev/input/event7") == 0);

    const char ev_input_chg[] =
        "ACTION=change\0SUBSYSTEM=input\0DEVNAME=input/event10";
    swm_input_uevent_parse(ev_input_chg, sizeof(ev_input_chg) - 1, &drm_hp, &act,
                           dev_path, sizeof(dev_path));
    assert(!drm_hp);
    assert(act == SWM_UEVENT_INPUT_CHANGE);
    assert(strcmp(dev_path, "/dev/input/event10") == 0);

    /* Non-evdev input nodes (mouse0, js0, traversal) must be ignored */
    const char ev_mouse[] =
        "ACTION=add\0SUBSYSTEM=input\0DEVNAME=input/mouse0\0";
    swm_input_uevent_parse(ev_mouse, sizeof(ev_mouse), &drm_hp, &act,
                           dev_path, sizeof(dev_path));
    assert(!drm_hp);
    assert(act == SWM_UEVENT_INPUT_NONE);
    assert(dev_path[0] == '\0');

    /* DRM hotplug still parsed cleanly */
    const char ev_drm[] =
        "change@/devices/pci0000:00/drm/card1\0"
        "ACTION=change\0"
        "SUBSYSTEM=drm\0"
        "HOTPLUG=1\0";
    swm_input_uevent_parse(ev_drm, sizeof(ev_drm), &drm_hp, &act,
                           dev_path, sizeof(dev_path));
    assert(drm_hp);
    assert(act == SWM_UEVENT_INPUT_NONE);
    assert(dev_path[0] == '\0');

    printf("[PASS] v0.17.2 DRM input hotplug & suspend/resume recovery helpers\n");
}

static void test_v0175_phase1_hardening_and_ergonomics(void) {
    /* 1. Configurable gap & corner_radius + safe non-regular file rejection */
    const char *p = "/tmp/wls_wm_v0175_cfg.conf";
    FILE *f = fopen(p, "w");
    assert(f != NULL);
    fprintf(f, "gap = 6\ncorner_radius = 0\n");
    fclose(f);

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(fabs(cfg.gap - 12.0) < 1e-6);
    assert(fabs(cfg.corner_radius - 10.0) < 1e-6);
    assert(swm_config_load_file(&cfg, p));
    assert(fabs(cfg.gap - 6.0) < 1e-6);
    assert(fabs(cfg.corner_radius - 0.0) < 1e-6);
    assert(!swm_config_load_file(&cfg, "/tmp")); /* directory rejected via S_ISREG */

    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_layout_init(&s.layout, 1280.0, 720.0, 1.0);
    swm_layout_apply_config(&s.layout, &cfg);
    assert(fabs(s.layout.gap - 6.0) < 1e-6);
    assert(fabs(s.layout.corner_radius - 0.0) < 1e-6);

    /* 2. Per-workspace urgent flag in swm_ipc_format_state() */
    struct swm_view v;
    memset(&v, 0, sizeof(v));
    v.mapped = true;
    v.urgent = true;
    v.app_id = "test";
    v.title = "urgent-win";
    swm_layout_add_view(&s.layout, &v);

    char buf[2048];
    size_t n = swm_ipc_format_state(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"urgent\":true") != NULL);
    assert(strstr(buf, "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,") != NULL);
    assert(strstr(buf, ",\"urgent\":true}") != NULL);

    swm_layout_remove_view(&s.layout, &v);
    swm_layout_finish(&s.layout);
    swm_config_free(&cfg);
    remove(p);
    printf("[PASS] v0.17.5 Phase 1 hardening, gap/corner_radius & workspace urgent IPC\n");
}

static void test_wave1_reliability_and_contracts(void) {
    /* 1. Unified booleans (true|false|on|off|yes|no|1|0, case-insensitive) + overlong line */
    const char *p = "/tmp/wls_wm_wave1_cfg.conf";
    FILE *f = fopen(p, "w");
    assert(f != NULL);
    fprintf(f,
            "direct_scanout = ON\n"
            "natural_scroll = Yes\n"
            "tap_to_click = OFF\n"
            "focus_follows_mouse = 1\n"
            "vrr = YES\n");
    /* Write a >1200-byte comment line followed by a valid key to verify clean truncation discard */
    fputc('#', f);
    for (int i = 0; i < 1200; i++) fputc('a', f);
    fputc('\n', f);
    fprintf(f, "gap = 8\n");
    fclose(f);

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, p));
    assert(cfg.direct_scanout == true);
    assert(cfg.natural_scroll == true);
    assert(cfg.tap_to_click == false);
    assert(cfg.focus_follows_mouse == true);
    assert(cfg.vrr_mode == SWM_VRR_ON);
    assert(fabs(cfg.gap - 8.0) < 1e-6);
    assert(cfg.background_color == 0x14171Eu);
    assert(cfg.focus_ring_color == 0x7FC8FFu);
    remove(p);

    /* 2. XKB validation helper */
    assert(swm_config_validate_xkb(&cfg)); /* NULL/default layout */
    free(cfg.xkb_layout);
    cfg.xkb_layout = strdup("us");
    assert(swm_config_validate_xkb(&cfg));
    free(cfg.xkb_layout);
    cfg.xkb_layout = strdup("nonexistent_xkb_layout_999");
    assert(!swm_config_validate_xkb(&cfg));
    free(cfg.xkb_layout);
    cfg.xkb_layout = NULL;
    swm_config_free(&cfg);

    /* 3. Exponential present retry backoff */
    uint32_t b = 0;
    uint32_t expected[] = { 2, 4, 8, 16, 32, 64, 100, 100 };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        b = swm_present_backoff_next(b);
        assert(b == expected[i]);
    }

    /* 4. Structured logger levels & file output */
    enum swm_log_level lvl = SWM_LOG_INFO;
    assert(swm_log_parse_level("ERROR", &lvl) && lvl == SWM_LOG_ERROR);
    assert(swm_log_parse_level("warn", &lvl) && lvl == SWM_LOG_WARN);
    assert(swm_log_parse_level("Info", &lvl) && lvl == SWM_LOG_INFO);
    assert(swm_log_parse_level("debug", &lvl) && lvl == SWM_LOG_DEBUG);
    assert(!swm_log_parse_level("verbose", &lvl));

    const char *logp = "/tmp/wls_wm_wave1_test.log";
    unlink(logp);
    swm_log_init("warn", logp);
    assert(swm_log_get_level() == SWM_LOG_WARN);
    swm_log(SWM_LOG_DEBUG, "test", "filtered-debug");
    swm_log(SWM_LOG_WARN, "test", "visible-warn");
    swm_log_finish();
    FILE *lf = fopen(logp, "r");
    assert(lf != NULL);
    char lbuf[512] = { 0 };
    size_t lread = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
    fclose(lf);
    unlink(logp);
    assert(lread > 0);
    assert(strstr(lbuf, "visible-warn") != NULL);
    assert(strstr(lbuf, "filtered-debug") == NULL);
    swm_log_set_level(SWM_LOG_INFO);

    /* 5. IPC get-state new fields + get-diagnostics + non-blocking write queue */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    s.start_time_ns = swm_now_ns() - 50000000ULL;
    s.diag_vk_device_lost = 1;
    s.diag_flip_timeouts = 2;
    s.session_lock_active = true;
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1280.0, 720.0, 1.5);

    struct swm_view v = { .id = 42, .mapped = true, .app_id = "wls-term", .title = "shell" };
    swm_layout_add_view(&s.layout, &v);

    char st_buf[2048];
    assert(swm_ipc_format_state(&s, st_buf, sizeof(st_buf)) > 0);
    assert(strstr(st_buf, "\"locked\":true") != NULL);
    assert(strstr(st_buf, "\"output_name\":\"nested\"") != NULL);
    assert(strstr(st_buf, "\"scale\":1.50") != NULL);
    assert(strstr(st_buf, "\"output\":{\"name\":\"nested\"") != NULL);

    const char *sock_path = "/tmp/wls_wm_wave1_ipc.sock";
    unlink(sock_path);
    assert(swm_ipc_init(&s, sock_path, test_ipc_action_cb));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(cfd >= 0);
    assert(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(write(cfd, "get-diagnostics\n", 16) == 16);
    for (int i = 0; i < 4; i++) {
        wl_event_loop_dispatch(s.loop, 10);
    }
    char dbuf[1024] = { 0 };
    ssize_t dn = read(cfd, dbuf, sizeof(dbuf) - 1);
    assert(dn > 0);
    dbuf[dn] = '\0';
    assert(strstr(dbuf, "\"ok\":true") != NULL);
    assert(strstr(dbuf, "\"vulkan_device_lost\":1") != NULL);
    assert(strstr(dbuf, "\"flip_timeouts\":2") != NULL);
    assert(strstr(dbuf, "\"atomic_kms\":false") != NULL);
    assert(strstr(dbuf, "\"drm_connector\":\"\"") != NULL);
    assert(strstr(dbuf, "\"clients\":0") != NULL);
    assert(strstr(dbuf, "\"views\":1") != NULL);
    assert(strstr(dbuf, "\"uptime_ms\":") != NULL);
    assert(strstr(dbuf, "\"locked\":true") != NULL);

    close(cfd);
    swm_ipc_finish(&s);
    swm_layout_remove_view(&s.layout, &v);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    wl_display_destroy(s.display);
    printf("[PASS] Wave 1 contracts (unified bools, XKB check, backoff, swm_log, get-diagnostics)\n");
}

static int dummy_release_cb(void *data) {
    int *fired = data;
    (*fired)++;
    return 0;
}

static void test_wave2_features(void) {
    /* 1. Shared theme = <path> include (depth=1, ~ expansion, override precedence) */
    char theme_path[128];
    char nested_theme[128];
    char cfg_path[128];
    snprintf(theme_path, sizeof(theme_path), "/tmp/wls_wm_w2_theme_%ld.conf", (long)getpid());
    snprintf(nested_theme, sizeof(nested_theme), "/tmp/wls_wm_w2_nested_%ld.conf", (long)getpid());
    snprintf(cfg_path, sizeof(cfg_path), "/tmp/wls_wm_w2_cfg_%ld.conf", (long)getpid());

    FILE *tf = fopen(theme_path, "w");
    assert(tf != NULL);
    fprintf(tf,
            "# light theme test\n"
            "bg     = #F4F6FA\n"
            "fg     = #1B2230FF\n"
            "accent = #1E6FD9\n"
            "muted  = #5C677D\n"
            "border = #C9D2E3\n");
    fclose(tf);

    FILE *cf = fopen(cfg_path, "w");
    assert(cf != NULL);
    fprintf(cf,
            "theme = %s\n"
            "focus_ring_color = #FF5500\n"
            "bind = Mod+u, scratchpad-next\n"
            "bind = Mod+Shift+u, scratchpad-add\n"
            "bind = Mod+Ctrl+u, unscratchpad\n"
            "bind = Mod+o, focus-output next\n"
            "bind = Mod+Shift+o, move-to-output DP-1\n",
            theme_path);
    fclose(cf);

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, cfg_path));
    assert(cfg.background_color == 0xF4F6FAu);
    assert(cfg.fg_color == 0x1B2230u);
    assert(cfg.focus_ring_color == 0xFF5500u); /* Explicit override beats theme accent */
    assert(cfg.muted_color == 0x5C677Du);
    assert(cfg.border_color == 0xC9D2E3u);
    assert(cfg.bind_count == 5);
    assert(cfg.binds[0].action == SWM_ACT_SCRATCHPAD_NEXT);
    assert(cfg.binds[1].action == SWM_ACT_SCRATCHPAD_ADD);
    assert(cfg.binds[2].action == SWM_ACT_UNSCRATCHPAD);
    assert(cfg.binds[3].action == SWM_ACT_FOCUS_OUTPUT);
    assert(cfg.binds[4].action == SWM_ACT_MOVE_TO_OUTPUT);

    /* Nested theme include (depth > 1) must be rejected */
    FILE *nf = fopen(nested_theme, "w");
    assert(nf != NULL);
    fprintf(nf, "theme = %s\n", theme_path);
    fclose(nf);
    cf = fopen(cfg_path, "w");
    assert(cf != NULL);
    fprintf(cf, "theme = %s\n", nested_theme);
    fclose(cf);
    assert(!swm_config_load_file(&cfg, cfg_path));
    assert(cfg.background_color == 0xF4F6FAu); /* Transactional rollback preserved previous */

    remove(theme_path);
    remove(nested_theme);
    remove(cfg_path);
    swm_config_free(&cfg);

    /* 2. Multi-window scratchpad cycling + unscratchpad + safe removal */
    struct swm_layout l;
    swm_layout_init(&l, 1280.0, 720.0, 1.0);
    struct swm_view v1 = { .id = 1, .mapped = true, .app_id = "sp1", .title = "one" };
    struct swm_view v2 = { .id = 2, .mapped = true, .app_id = "sp2", .title = "two" };
    struct swm_view v3 = { .id = 3, .mapped = true, .app_id = "sp3", .title = "three" };
    struct swm_view v4 = { .id = 4, .mapped = true, .app_id = "main", .title = "keep" };
    swm_layout_add_view(&l, &v1);
    swm_layout_add_view(&l, &v2);
    swm_layout_add_view(&l, &v3);
    swm_layout_add_view(&l, &v4);

    swm_layout_focus_view(&l, &v1);
    swm_layout_scratchpad_add(&l);
    swm_layout_focus_view(&l, &v2);
    swm_layout_scratchpad_add(&l);
    swm_layout_focus_view(&l, &v3);
    swm_layout_scratchpad_add(&l);
    assert(l.scratchpad_count == 3);
    assert(v1.in_scratchpad && v1.scratchpad_hidden);
    assert(v2.in_scratchpad && v2.scratchpad_hidden);
    assert(v3.in_scratchpad && v3.scratchpad_hidden);

    /* Toggle reveals active scratchpad slot (v3), next cycles v3 -> v1 -> v2 -> v3 */
    swm_layout_toggle_scratchpad(&l);
    assert(!v3.scratchpad_hidden && swm_layout_focused_view(&l) == &v3);
    swm_layout_scratchpad_next(&l);
    assert(v3.scratchpad_hidden && !v1.scratchpad_hidden && swm_layout_focused_view(&l) == &v1);
    swm_layout_scratchpad_next(&l);
    assert(v1.scratchpad_hidden && !v2.scratchpad_hidden && swm_layout_focused_view(&l) == &v2);
    swm_layout_scratchpad_next(&l);
    assert(v2.scratchpad_hidden && !v3.scratchpad_hidden && swm_layout_focused_view(&l) == &v3);

    /* Unscratchpad detaches v3 cleanly while keeping it visible */
    swm_layout_unscratchpad(&l);
    assert(!v3.in_scratchpad && !v3.scratchpad_hidden && l.scratchpad_count == 2);

    /* Removing a scratchpad view compacts the ring with zero dangling pointers */
    swm_layout_remove_view(&l, &v1);
    assert(l.scratchpad_count == 1 && l.scratchpad_view == &v2);
    swm_layout_remove_view(&l, &v2);
    assert(l.scratchpad_count == 0 && l.scratchpad_view == NULL);
    swm_layout_remove_view(&l, &v3);
    swm_layout_remove_view(&l, &v4);
    swm_layout_finish(&l);

    /* 3. Per-frame syncobj budget helper & one-shot release poll timer */
    assert(swm_syncobj_budget_remaining(1000ULL, 400ULL) == 600ULL);
    assert(swm_syncobj_budget_remaining(1000ULL, 1000ULL) == 0ULL);
    assert(swm_syncobj_budget_remaining(1000ULL, 1500ULL) == 0ULL);

    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    int rel_fired = 0;
    s.release_timer = wl_event_loop_add_timer(s.loop, dummy_release_cb, &rel_fired);
    assert(s.release_timer != NULL);
    swm_pacing_schedule_release_poll(&s, false);
    assert(!s.release_timer_armed);
    swm_pacing_schedule_release_poll(&s, true);
    assert(s.release_timer_armed);
    swm_pacing_schedule_release_poll(&s, false);
    assert(!s.release_timer_armed);
    wl_event_source_remove(s.release_timer);

    /* 4. get-state additive "outputs":[...] JSON array */
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1280.0, 720.0, 1.0);
    char jbuf[4096];
    assert(swm_ipc_format_state(&s, jbuf, sizeof(jbuf)) > 0);
    assert(strstr(jbuf, "\"outputs\":[{\"name\":\"nested\",\"active\":true,\"active_workspace\":0") != NULL);

    /* 5. Wave 3 audit: swm_log control-char / ANSI sanitization & O_NOFOLLOW log_path */
    char log_path[128], log_link[128];
    snprintf(log_path, sizeof(log_path), "/tmp/wls_wm_w3_log_%ld.log", (long)getpid());
    snprintf(log_link, sizeof(log_link), "/tmp/wls_wm_w3_link_%ld.log", (long)getpid());
    remove(log_path);
    remove(log_link);

    swm_log_init("debug", log_path);
    swm_log(SWM_LOG_DEBUG, "audit", "title=\x1b]52;c;evil\a\nforged_line\r");
    swm_log_finish();

    FILE *lf = fopen(log_path, "r");
    assert(lf != NULL);
    char lbuf[512] = { 0 };
    size_t lread = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
    fclose(lf);
    assert(lread > 0);
    assert(strchr(lbuf, '\x1b') == NULL);
    assert(strchr(lbuf, '\r') == NULL);
    /* Must be a single log line (only 1 trailing newline) */
    char *first_nl = strchr(lbuf, '\n');
    assert(first_nl != NULL && first_nl[1] == '\0');

    /* Symlink log_path must be refused (O_NOFOLLOW) */
    assert(symlink(log_path, log_link) == 0);
    swm_log_init("info", log_link);
    swm_log(SWM_LOG_INFO, "audit", "must_not_append_through_symlink");
    swm_log_finish();
    lf = fopen(log_path, "r");
    assert(lf != NULL);
    char lbuf2[512] = { 0 };
    size_t lread2 = fread(lbuf2, 1, sizeof(lbuf2) - 1, lf);
    fclose(lf);
    assert(lread2 == lread);
    assert(strstr(lbuf2, "must_not_append_through_symlink") == NULL);
    remove(log_link);
    remove(log_path);
    swm_log_set_level(SWM_LOG_INFO);

    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    wl_display_destroy(s.display);
    printf("[PASS] Wave 2+3 features (theme include/override/depth=1, multi-scratchpad, release timer, outputs[], log sanitization)\n");
}

static void test_vk_retire_slot_and_fence_mask(void) {
    /* Frame 0 is still in flight (busy_mask=0x1), frame 1 is next unsubmitted slot (signaled).
     * Retirement MUST bind to slot 0 (last_rendered_frame_idx=0), never slot 1. */
    assert(swm_vk_retire_pick_slot(0x1u, 0u, 2u) == 0u);
    assert(swm_vk_retire_pick_slot(0x2u, 1u, 2u) == 1u);
    /* If last_rendered_frame_idx=0 already signaled but older slot 1 is still unsignaled,
     * bind to slot 1 rather than an already-signaled slot. */
    assert(swm_vk_retire_pick_slot(0x2u, 0u, 2u) == 1u);
    /* Both slots in flight: prefer last_rendered_frame_idx */
    assert(swm_vk_retire_pick_slot(0x3u, 1u, 2u) == 1u);
    assert(swm_vk_retire_pick_slot(0x3u, 0u, 2u) == 0u);

    /* Polling with only the OTHER (already-signaled) fence must NOT destroy the texture */
    uint32_t mask = 0x1u;
    assert(!swm_vk_retire_should_destroy(&mask, 0x2u, true));
    assert(mask == 0x1u);
    /* Once frame 0 signals, but a secondary CRTC target is still busy, still defer */
    assert(!swm_vk_retire_should_destroy(&mask, 0x1u, false));
    assert(mask == 0x0u);
    /* Once secondary CRTC target is also idle, destroy safely */
    assert(swm_vk_retire_should_destroy(&mask, 0x0u, true));

    /* Out-of-order completion when both frame fences were busy at retirement time */
    mask = 0x3u;
    assert(!swm_vk_retire_should_destroy(&mask, 0x2u, true));
    assert(mask == 0x1u);
    assert(swm_vk_retire_should_destroy(&mask, 0x1u, true));
    assert(mask == 0x0u);

    printf("[PASS] Vulkan texture retirement fence-mask & slot selection regression\n");
}

static void test_v0220_waves1_to_3(void) {
    /* 1. resolution = auto default, explicit override, and output_rule parsing/matching */
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.output_res_auto == true);
    assert(cfg.output_w == 1280 && cfg.output_h == 720);
    assert(cfg.has_fg_color && cfg.has_muted_color && cfg.has_border_color);
    swm_config_free(&cfg);

    char tmp_dir[128], theme_dir[160], theme_path[192], cfg_path[192];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/wls_wm_v0220_%ld", (long)getpid());
    snprintf(theme_dir, sizeof(theme_dir), "%s/wls", tmp_dir);
    snprintf(theme_path, sizeof(theme_path), "%s/theme.conf", theme_dir);
    snprintf(cfg_path, sizeof(cfg_path), "%s/config.conf", tmp_dir);
    mkdir(tmp_dir, 0755);
    mkdir(theme_dir, 0755);

    /* Auto-loaded $XDG_CONFIG_HOME/wls/theme.conf applies before user config keys */
    FILE *tf = fopen(theme_path, "w");
    assert(tf != NULL);
    fprintf(tf,
            "BG = #000000 # pure black test\n"
            "fg = #111111\n"
            "accent = #1E6FD9\n"
            "muted = #5C677D\n"
            "border = #C9D2E3\n"
            "unknown_future_key = #ABCDEF\n");
    fclose(tf);

    FILE *cf = fopen(cfg_path, "w");
    assert(cf != NULL);
    fprintf(cf,
            "resolution = auto\n"
            "output_rule = DP-1, mode=2560x1440@144, scale=1.25, enabled=true\n"
            "output_rule = HDMI-A-1, enabled=false\n"
            "focus_ring_color = #FF5500\n");
    fclose(cf);

    setenv("XDG_CONFIG_HOME", tmp_dir, 1);
    memset(&cfg, 0, sizeof(cfg));
    assert(swm_config_load_file(&cfg, cfg_path));
    assert(cfg.output_res_auto == true);
    /* Auto-loaded bg (#000000) and fg (#111111) preserved; explicit focus_ring_color overrides accent */
    assert(cfg.background_color == 0x000000u);
    assert(cfg.fg_color == 0x111111u && cfg.has_fg_color);
    assert(cfg.focus_ring_color == 0xFF5500u);
    assert(cfg.output_rule_count == 2);

    const struct swm_output_rule *r_dp = swm_config_match_output_rule(&cfg, "DP-1");
    assert(r_dp != NULL && r_dp->has_mode && r_dp->width == 2560 && r_dp->height == 1440 && r_dp->hz == 144);
    assert(r_dp->has_scale && fabs(r_dp->scale - 1.25) < 1e-6);
    assert(r_dp->has_enabled && r_dp->enabled == true);

    const struct swm_output_rule *r_hdmi = swm_config_match_output_rule(&cfg, "HDMI-A-1");
    assert(r_hdmi != NULL && r_hdmi->has_enabled && r_hdmi->enabled == false);
    assert(swm_config_match_output_rule(&cfg, "eDP-1") == NULL);

    /* Explicit resolution clears output_res_auto */
    cf = fopen(cfg_path, "w");
    assert(cf != NULL);
    fprintf(cf, "resolution = 1920x1080@120\n");
    fclose(cf);
    swm_config_free(&cfg);
    assert(swm_config_load_file(&cfg, cfg_path));
    assert(cfg.output_res_auto == false && cfg.output_w == 1920 && cfg.output_h == 1080 && cfg.output_hz == 120);
    swm_config_free(&cfg);

    unlink(cfg_path);
    unlink(theme_path);
    rmdir(theme_dir);
    rmdir(tmp_dir);
    setenv("XDG_CONFIG_HOME", "/tmp/wls_wm_hermetic_empty_cfg", 1);

    /* 2. Overlay pretty-labeling, 1-based workspaces, #000000 handling, and <=960px width cap */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_config_init_defaults(&s.config);
    s.config.background_color = 0xF4F6FAu; /* light theme */
    s.config.fg_color = 0x000000u;         /* pure black must NOT fall back to white! */
    s.config.has_fg_color = true;
    swm_layout_init(&s.layout, 1280.0, 720.0, 1.0);

    struct swm_keybind kb_ws = { .action = SWM_ACT_FOCUS_WORKSPACE, .arg = "0", .mods = SWM_MOD_SUPER, .sym = XKB_KEY_1 };
    struct swm_keybind kb_launch = {
        .action = SWM_ACT_SPAWN,
        .arg = "sh -c 'for l in fuzzel wmenu-run rofi; do exec \"$l\"; done'",
        .mods = SWM_MOD_SUPER, .sym = XKB_KEY_d,
    };
    char kbuf[32], abuf[64];
    swm_overlay_format_bind(&kb_ws, kbuf, sizeof(kbuf), abuf, sizeof(abuf));
    assert(strstr(abuf, "workspace 1") != NULL);
    swm_overlay_format_bind(&kb_launch, kbuf, sizeof(kbuf), abuf, sizeof(abuf));
    assert(strcmp(abuf, "app launcher") == 0);

    g_last_overlay_w = 0;
    g_last_overlay_h = 0;
    s.vk = (struct swm_vk *)(uintptr_t)1;
    swm_overlay_rebuild(&s);
    assert(g_last_overlay_w > 0 && g_last_overlay_w <= 960u);
    assert(g_last_overlay_h > 0);
    s.vk = NULL;

    /* 3. Screencopy stride%4 validation */
    assert(swm_screencopy_validate_buffer(WL_SHM_FORMAT_ARGB8888, 100, 100, 400, 100, 100));
    assert(!swm_screencopy_validate_buffer(WL_SHM_FORMAT_ARGB8888, 100, 100, 402, 100, 100));

    /* 4. Per-workspace fullscreen isolation (swm_layout_fullscreen_view_for_ws + swm_layout_is_view_visible) */
    struct swm_view v0 = { .id = 1, .mapped = true, .app_id = "mpv", .title = "video" };
    struct swm_view v1 = { .id = 2, .mapped = true, .app_id = "term", .title = "sh" };
    struct swm_view v_flt = { .id = 3, .mapped = true, .app_id = "calc", .title = "Calc" };
    struct swm_view v_stk = { .id = 4, .mapped = true, .app_id = "pip", .title = "PiP" };
    swm_layout_add_view(&s.layout, &v0);
    swm_layout_toggle_fullscreen(&s.layout);
    struct swm_workspace *ws0 = s.layout.active_ws;
    swm_layout_switch_workspace(&s.layout, 1);
    swm_layout_add_view(&s.layout, &v1);
    struct swm_workspace *ws1 = s.layout.active_ws;
    swm_layout_add_floating(&s.layout, &v_flt, 320.0, 240.0, false);
    swm_layout_add_floating(&s.layout, &v_stk, 320.0, 180.0, true);

    assert(swm_layout_fullscreen_view_for_ws(&s.layout, ws0) == &v0);
    assert(swm_layout_fullscreen_view_for_ws(&s.layout, ws1) == NULL);

    /* Simulate primary CRTC on ws0 (fullscreen active) -> floating/sticky occluded on ws0 */
    s.layout.active_ws = ws0;
    s.layout.cached_fullscreen_view = &v0;
    assert(swm_layout_is_view_visible(&s.layout, &v0));
    assert(!swm_layout_is_view_visible(&s.layout, &v_flt));
    assert(!swm_layout_is_view_visible(&s.layout, &v_stk));

    /* Simulate secondary CRTC on ws1 even while primary cached_fullscreen_view points to v0 on ws0 */
    s.layout.active_ws = ws1;
    assert(swm_layout_is_view_visible(&s.layout, &v_flt));
    assert(swm_layout_is_view_visible(&s.layout, &v_stk));

    /* Simulate secondary CRTC on uncreated workspace (active_ws == NULL): non-sticky hidden, sticky visible */
    s.layout.active_ws = NULL;
    assert(!swm_layout_is_view_visible(&s.layout, &v_flt));
    assert(swm_layout_is_view_visible(&s.layout, &v_stk));

    /* Restore active_ws = ws1 and remove extra floating views before IPC test */
    s.layout.active_ws = ws1;
    swm_layout_remove_view(&s.layout, &v_stk);
    swm_layout_remove_view(&s.layout, &v_flt);
    swm_layout_focus_view(&s.layout, &v1);

    /* 5. IPC get-state scratchpad_count + tail truncation safety + get-windows sticky/scratchpad */
    swm_layout_toggle_sticky(&s.layout);
    swm_layout_scratchpad_add(&s.layout);
    char big[4096];
    size_t n_big = swm_ipc_format_state(&s, big, sizeof(big));
    assert(n_big > 0);
    assert(strstr(big, "\"scratchpad_count\":1") != NULL);

    /* Small buffer must still terminate cleanly with "]}\n" */
    for (size_t cap = 260; cap <= 420; cap += 20) {
        char tiny[512];
        size_t n = swm_ipc_format_state(&s, tiny, cap);
        assert(n > 3 && n < cap);
        assert(tiny[n - 1] == '\n' && tiny[n - 2] == '}' && tiny[n - 3] == ']');
    }

    char wjson[4096];
    assert(swm_ipc_format_windows(&s, wjson, sizeof(wjson)) > 0);
    assert(strstr(wjson, "\"sticky\":true") != NULL);
    assert(strstr(wjson, "\"scratchpad\":true") != NULL);

    swm_layout_remove_view(&s.layout, &v1);
    swm_layout_remove_view(&s.layout, &v0);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    printf("[PASS] v0.22.0 Waves 1-3 (auto-res, output_rule, auto-theme, overlay<=960px/#000000, stride%%4, per-ws FS, IPC tail & scratchpad)\n");
}

int main(void) {
    setenv("XDG_CONFIG_HOME", "/tmp/wls_wm_hermetic_empty_cfg", 1);
    test_spring_critically_damped();
    test_spring_velocity_handoff();
    test_fractional_pixel_snapping();
    test_scrollable_strip_and_big_screen_ergonomics();
    test_workspaces_and_scale_overview();
    test_config_parser();
    test_floating_sticky_rules_and_struts();
    test_maximize_fullscreen_and_resize();
    test_remember_rule_workspace_uaf_regression();
    test_v04_drm_config_and_mod_auto();
    test_v05_ipc_socket_and_json();
    test_v06_csd_pointer_geometry_offset();
    test_v061_audit_regressions();
    test_v062_audit_regressions();
    test_overlay_truncation_safety();
    test_cursor_shapes_and_shm();
    test_v082_hardening_invariants();
    test_v090_input_config_and_ipc();
    test_v0100_screencopy_and_dnd();
    test_v0110_external_display_and_scale();
    test_v0130_idle_wake_and_parent_view();
    test_v0140_p0_protocols();
    test_v0141_security_and_perf_hardening();
    test_v0160_ergonomics_polish();
    test_v0170_gpu_and_drm_optimizations();
    test_v0172_input_hotplug_and_resume();
    test_v0175_phase1_hardening_and_ergonomics();
    test_wave1_reliability_and_contracts();
    test_wave2_features();
    test_vk_retire_slot_and_fence_mask();
    test_v0220_waves1_to_3();
    printf("All wls-wm tests passed!\n");
    return 0;
}
