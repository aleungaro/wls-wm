#include "server.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_spring_critically_damped(void) {
    struct swm_spring s;
    swm_spring_init(&s, 0.0, 800.0, 1.0, 0.05);
    swm_spring_set_target(&s, 640.0);
    assert(s.active);

    double prev = s.pos;
    int steps = 0;
    while (swm_spring_step(&s, 1.0 / 120.0) && steps < 500) {
        /* Critically damped from rest must increase monotonically with zero overshoot */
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

    /* Retarget mid-flight: velocity must be preserved smoothly */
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

        swm_layout_remove_view(&l, &v3);
        swm_layout_remove_view(&l, &v2);
        swm_layout_remove_view(&l, &v1);
    }
    printf("[PASS] fractional physical pixel grid snapping (1.0x..2.0x)\n");
}

static void test_scrollable_strip_spatial_constancy(void) {
    struct swm_layout l;
    swm_layout_init(&l, 1280.0, 720.0, 1.0);

    struct swm_view v1 = {0}, v2 = {0}, v3 = {0};
    swm_layout_add_view(&l, &v1);
    double v1_w_initial = v1.w;
    double v1_h_initial = v1.h;

    /* Opening v2 and v3 MUST NOT shrink v1 (spatial constancy) */
    swm_layout_add_view(&l, &v2);
    swm_layout_add_view(&l, &v3);
    assert(l.column_count == 3);
    assert(fabs(v1.w - v1_w_initial) < 1e-6);
    assert(fabs(v1.h - v1_h_initial) < 1e-6);

    /* Focus is on v3, which overflowed viewport -> camera target must pan right */
    assert(l.focused == &v3);
    assert(l.camera.target > 0.0);

    /* Snap camera to target and verify hit-test hits v3 */
    swm_spring_snap(&l.camera, l.camera.target);
    double sx = 0, sy = 0;
    struct swm_view *hit = swm_layout_view_at(&l, 1000.0, 360.0, &sx, &sy);
    assert(hit == &v3);

    /* Focus left twice -> back to v1, camera target returns to 0 */
    swm_layout_focus_dir(&l, -1);
    assert(l.focused == &v2);
    swm_layout_focus_dir(&l, -1);
    assert(l.focused == &v1);
    assert(fabs(l.camera.target) < 1e-6);

    /* Cycle width preset on v1 (50% -> 67% -> 100%) */
    swm_layout_cycle_width(&l);
    assert(v1.w > v1_w_initial);
    double v1_w_67 = v1.w;
    swm_layout_cycle_width(&l);
    assert(v1.w > v1_w_67);

    /* Move v1 right -> v2 becomes first column */
    swm_layout_move_column(&l, 1);
    assert(v2.x < v1.x);

    /* Cleanup */
    swm_layout_remove_view(&l, &v1);
    assert(l.focused == &v3 || l.focused == &v2);
    swm_layout_remove_view(&l, &v2);
    swm_layout_remove_view(&l, &v3);
    assert(l.column_count == 0);
    assert(l.focused == NULL);

    /* Minimap hold window must NOT trigger redundant redraws once spring settles */
    swm_spring_snap(&l.camera, 0.0);
    l.minimap_alpha = 1.0;
    uint64_t t0 = 1000000000ULL;
    l.last_scroll_ns = t0;
    int next_ms = -1;
    bool changed = swm_layout_tick(&l, 1.0 / 120.0, t0 + 100000000ULL, &next_ms);
    assert(!changed);
    assert(next_ms == 400);
    /* After 500ms hold, fade starts and triggers redraws until alpha reaches 0 */
    changed = swm_layout_tick(&l, 0.1, t0 + 600000000ULL, &next_ms);
    assert(changed);
    assert(l.minimap_alpha < 1.0);

    printf("[PASS] scrollable strip spatial constancy, panning, reorder, minimap hold\n");
}

static void test_config_parser(void) {
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(cfg.bind_count > 0);

    /* Load shipped config.conf */
    assert(swm_config_load_file(&cfg, "config.conf"));
    assert(cfg.mod_mask == SWM_MOD_ALT);

    const struct swm_keybind *b = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_Return);
    assert(b && b->action == SWM_ACT_SPAWN && strcmp(b->arg, "alacritty") == 0);

    b = swm_config_match_bind(&cfg, SWM_MOD_ALT, XKB_KEY_F1);
    assert(b && b->action == SWM_ACT_SHOW_HOTKEYS);

    b = swm_config_match_bind(&cfg, SWM_MOD_ALT | SWM_MOD_SHIFT, XKB_KEY_question);
    assert(b && b->action == SWM_ACT_SHOW_HOTKEYS);

    /* Case-insensitive Shift+key normalization (XKB delivers uppercase H when Shift held) */
    b = swm_config_match_bind(&cfg, SWM_MOD_ALT | SWM_MOD_SHIFT, XKB_KEY_H);
    assert(b && b->action == SWM_ACT_MOVE_LEFT);

    /* Custom config with mod = super + transactional failure preserving active config */
    const char *good_path = "/tmp/scrollwm_test_good.conf";
    const char *bad_path = "/tmp/scrollwm_test_bad.conf";

    FILE *fg = fopen(good_path, "w");
    assert(fg);
    fprintf(fg, "mod = super\nbind = Mod+Ctrl+t, spawn foot --title test\nbind = Mod+q, close\n");
    fclose(fg);

    assert(swm_config_load_file(&cfg, good_path));
    assert(cfg.mod_mask == SWM_MOD_SUPER);
    assert(cfg.bind_count == 2);
    b = swm_config_match_bind(&cfg, SWM_MOD_SUPER | SWM_MOD_CTRL, XKB_KEY_t);
    assert(b && b->action == SWM_ACT_SPAWN && strcmp(b->arg, "foot --title test") == 0);

    FILE *fb = fopen(bad_path, "w");
    assert(fb);
    fprintf(fb, "bind = Mod+Return, nonexistent-action\n");
    fclose(fb);

    /* Invalid file must fail AND leave previous valid config intact */
    assert(!swm_config_load_file(&cfg, bad_path));
    assert(cfg.bind_count == 2);
    assert(swm_config_match_bind(&cfg, SWM_MOD_SUPER, XKB_KEY_q) != NULL);

    unlink(good_path);
    unlink(bad_path);
    swm_config_free(&cfg);

    /* XDG_CONFIG_HOME auto-bootstrap on first run */
    const char *xdg_tmp = "/tmp/scrollwm_xdg_test";
    const char *xdg_dir = "/tmp/scrollwm_xdg_test/scrollwm";
    const char *xdg_file = "/tmp/scrollwm_xdg_test/scrollwm/config.conf";
    unlink(xdg_file);
    rmdir(xdg_dir);
    rmdir(xdg_tmp);

    setenv("XDG_CONFIG_HOME", xdg_tmp, 1);
    unsetenv("SCROLLWM_CONFIG");
    assert(swm_config_load_auto(&cfg, NULL));
    assert(access(xdg_file, R_OK) == 0);
    assert(cfg.path && strcmp(cfg.path, xdg_file) == 0);
    assert(cfg.bind_count == 15);

    unlink(xdg_file);
    rmdir(xdg_dir);
    rmdir(xdg_tmp);
    swm_config_free(&cfg);
    printf("[PASS] config parser, mod aliasing, Shift normalization, XDG auto-bootstrap\n");
}

/* Minimal stub for overlay.c unit tests */
bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height) {
    (void)vk; (void)rgba_pixels; (void)width; (void)height;
    return true;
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

int main(void) {
    test_spring_critically_damped();
    test_spring_velocity_handoff();
    test_fractional_pixel_snapping();
    test_scrollable_strip_spatial_constancy();
    test_config_parser();
    test_overlay_truncation_safety();
    printf("All scrollwm core tests passed!\n");
    return 0;
}
