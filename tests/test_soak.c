#define _POSIX_C_SOURCE 200809L
#include "server.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-protocol.h>

#include "ext-session-lock-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

/* ---------- Minimal Renderer / Seat Stubs ---------- */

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

/* ---------- Deterministic PRNG (xorshift64) ---------- */

static uint64_t g_rng = 0x5EED150A00001501ULL;

static uint64_t rng_next(void) {
    uint64_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_rng = x;
    return x;
}

static uint32_t rng_u32(uint32_t bound) {
    return (uint32_t)(rng_next() % bound);
}

/* ---------- 1. 500x Window Lifecycle & Workspace Pruning Soak ---------- */

#define SOAK_MAX_POOL 24

static struct swm_view *soak_alloc_view(int id) {
    struct swm_view *v = calloc(1, sizeof(*v));
    assert(v != NULL);
    v->mapped = true;

    char buf[64];
    static const char *const app_ids[] = {
        "firefox", "wls-term", "foot", "mpv", "code", "gimp", "pavucontrol"
    };
    const char *aid = app_ids[id % (int)(sizeof(app_ids) / sizeof(app_ids[0]))];
    v->app_id = strdup(aid);
    snprintf(buf, sizeof(buf), "Soak Window #%d \"quoted\" \\path", id);
    v->title = strdup(buf);
    assert(v->app_id && v->title);
    return v;
}

static void soak_free_view(struct swm_view *v) {
    if (!v) return;
    free(v->app_id);
    free(v->title);
    free(v);
}

static void verify_layout_invariants(const struct swm_layout *l,
                                     struct swm_view *const *pool,
                                     int pool_count) {
    assert(l->workspace_count >= 1);
    assert(l->active_ws != NULL);

    int ws_seen = 0;
    bool active_found = false;
    const struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        assert(ws->index == ws_seen);
        if (ws == l->active_ws) active_found = true;

        int col_seen = 0;
        const struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            assert(col->ws == ws);
            int v_seen = 0;
            const struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                assert(!v->floating);
                assert(v->column == col);
                assert(v->w > 0.0 && v->h > 0.0);
                v_seen++;
            }
            assert(v_seen == col->view_count);
            assert(v_seen > 0);
            col_seen++;
        }
        assert(col_seen == ws->column_count);
        ws_seen++;
    }
    assert(ws_seen == l->workspace_count);
    assert(active_found);

    if (l->cached_fullscreen_view) {
        assert(l->cached_fullscreen_view->fullscreen);
    }

    /* Verify no dangling parent_view pointers in live pool */
    for (int i = 0; i < pool_count; i++) {
        if (pool[i]->parent_view != NULL) {
            bool found = false;
            for (int j = 0; j < pool_count; j++) {
                if (pool[j] == pool[i]->parent_view) {
                    found = true;
                    break;
                }
            }
            assert(found);
        }
    }
}

static void soak_window_lifecycle_and_workspaces(void) {
    struct swm_config cfg;
    swm_config_init_defaults(&cfg);
    assert(swm_config_load_file(&cfg, "config.conf"));

    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.25);
    swm_layout_apply_config(&l, &cfg);
    l.strut_top = 28.0;

    struct swm_view *pool[SOAK_MAX_POOL];
    int pool_count = 0;
    int next_id = 1;
    uint64_t now_ns = 1000000000ULL;

    for (int iter = 0; iter < 500; iter++) {
        /* Open a window when pool has room (keep cycling open/close) */
        if (pool_count == 0 || (pool_count < SOAK_MAX_POOL && rng_u32(10) < 6)) {
            struct swm_view *v = soak_alloc_view(next_id++);
            uint32_t kind = rng_u32(10);
            if (kind < 6) {
                swm_layout_add_view(&l, v);
                swm_layout_apply_view_rules(&l, &cfg, v);
            } else if (kind < 8) {
                swm_layout_add_floating(&l, v, 500.0 + (double)rng_u32(400),
                                        320.0 + (double)rng_u32(300), rng_u32(2) == 0);
            } else if (pool_count > 0) {
                v->parent_view = pool[rng_u32((uint32_t)pool_count)];
                swm_layout_add_floating_over_parent(&l, v, 420.0, 260.0);
            } else {
                swm_layout_add_view(&l, v);
            }
            pool[pool_count++] = v;
        }

        /* Run a burst of focus/resize/state/workspace operations */
        for (int op = 0; op < 6; op++) {
            uint32_t act = rng_u32(20);
            switch (act) {
            case 0:  swm_layout_focus_dir(&l, -1); break;
            case 1:  swm_layout_focus_dir(&l, +1); break;
            case 2:  swm_layout_focus_vert(&l, -1); break;
            case 3:  swm_layout_focus_vert(&l, +1); break;
            case 4:  swm_layout_resize_focused(&l, 80.0, 40.0); break;
            case 5:  swm_layout_resize_focused(&l, -80.0, -40.0); break;
            case 6:  swm_layout_maximize_column(&l); break;
            case 7:  swm_layout_toggle_fullscreen(&l); break;
            case 8:  swm_layout_toggle_floating(&l); break;
            case 9:  swm_layout_toggle_sticky(&l); break;
            case 10: swm_layout_switch_workspace(&l, +1); break;
            case 11: swm_layout_switch_workspace(&l, -1); break;
            case 12: swm_layout_move_to_workspace(&l, +1); break;
            case 13: swm_layout_move_to_workspace(&l, -1); break;
            case 14: swm_layout_consume_window(&l); break;
            case 15: swm_layout_expel_window(&l); break;
            case 16: swm_layout_move_column(&l, rng_u32(2) ? 1 : -1); break;
            case 17: swm_layout_cycle_width(&l); break;
            case 18: swm_layout_toggle_overview(&l); break;
            case 19:
                if (pool_count > 0) {
                    struct swm_view *rv = pool[rng_u32((uint32_t)pool_count)];
                    swm_layout_resize_view(&l, rv, 600.0 + (double)rng_u32(400),
                                           400.0 + (double)rng_u32(300));
                    swm_layout_set_view_maximized(&l, rv, rng_u32(2) == 0);
                    if (rng_u32(4) == 0) {
                        swm_layout_set_fullscreen(&l, rv, rng_u32(2) == 0);
                    }
                    swm_layout_center_column(&l);
                }
                break;
            default:
                break;
            }
        }

        /* Hit-test & spring tick */
        double sx = 0.0, sy = 0.0;
        (void)swm_layout_view_at(&l, (double)rng_u32(1920), (double)rng_u32(1080), &sx, &sy);
        swm_layout_scroll_delta(&l, (double)((int)rng_u32(201) - 100));
        now_ns += 8333333ULL;
        int next_ms = 0;
        (void)swm_layout_tick(&l, 1.0 / 120.0, now_ns, &next_ms);

        /* Close a random window (forcing dynamic workspace pruning & parent cleanup) */
        if (pool_count > 0 && (pool_count >= SOAK_MAX_POOL - 2 || rng_u32(10) < 5)) {
            int idx = (int)rng_u32((uint32_t)pool_count);
            struct swm_view *dead = pool[idx];
            pool[idx] = pool[--pool_count];
            swm_layout_remove_view(&l, dead);
            soak_free_view(dead);
        }

        verify_layout_invariants(&l, pool, pool_count);
    }

    /* Drain all remaining windows and verify clean empty state + pruning */
    while (pool_count > 0) {
        struct swm_view *dead = pool[--pool_count];
        swm_layout_remove_view(&l, dead);
        soak_free_view(dead);
    }
    assert(l.workspace_count == 1);
    assert(l.active_ws->column_count == 0);
    assert(wl_list_empty(&l.floating_views));
    assert(swm_layout_focused_view(&l) == NULL);
    assert(swm_layout_fullscreen_view(&l) == NULL);

    swm_layout_finish(&l);
    swm_config_free(&cfg);
    printf("[SOAK PASS] 500x window lifecycle, state toggles, workspace switching & pruning\n");
}

/* ---------- 2. 200x Output Scale & Cursor Stress ---------- */

static void soak_output_scale_and_cursor(void) {
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 2560.0, 1440.0, 1.0);
    swm_cursor_init(&s);

    struct swm_view v1 = { .mapped = true, .app_id = "foot", .title = "Scale1" };
    struct swm_view v2 = { .mapped = true, .app_id = "firefox", .title = "Scale2" };
    swm_layout_add_view(&s.layout, &v1);
    swm_layout_add_view(&s.layout, &v2);

    struct swm_surface cur_surf;
    memset(&cur_surf, 0, sizeof(cur_surf));
    cur_surf.has_buffer = true;
    cur_surf.buffer_scale = 2;

    /* Heap-allocate SHM cursor pixel buffer so ASan detects any OOB read */
    uint32_t *big_shm = calloc(128u * 128u, sizeof(uint32_t));
    assert(big_shm != NULL);
    for (size_t i = 0; i < 128u * 128u; i++) {
        big_shm[i] = 0x80ABCDEFu;
    }

    static const double scales[] = {
        0.5, 0.75, 1.0, 1.1, 1.25, 1.33, 1.5, 1.75, 2.0, 2.25, 2.5, 3.0, 3.5, 4.0
    };
    static const int32_t extreme_hots[] = {
        0, 1, 7, 32, 63, 64, -1, -1000, 10000, INT32_MIN, INT32_MAX
    };
    static const int32_t shm_dims[] = { 1, 16, 24, 32, 64, 96, 128 };
    static const int32_t bscales[] = { -5, 0, 1, 2, 3, 4, 16, 32 };

    for (int i = 0; i < 200; i++) {
        double sc = scales[i % (int)(sizeof(scales) / sizeof(scales[0]))];
        swm_layout_resize_viewport(&s.layout, 2560.0 / sc, 1440.0 / sc, sc);

        /* Verify physical pixel grid snapping holds across fractional scales */
        double px_x = v1.x * sc;
        double px_w = v1.w * sc;
        assert(fabs(px_x - round(px_x)) < 1e-6);
        assert(fabs(px_w - round(px_w)) < 1e-6);

        /* Shape mode: valid shapes 1..36 + out-of-range fallback */
        uint32_t shape = (i % 10 == 0) ? (uint32_t)(i == 0 ? 0 : UINT32_MAX) : (uint32_t)((i % 36) + 1);
        swm_cursor_set_shape(&s, shape);
        swm_cursor_on_scale_change(&s);
        assert(s.cursor_phys_hot_x >= 0 && s.cursor_phys_hot_x < SWM_CURSOR_SIZE);
        assert(s.cursor_phys_hot_y >= 0 && s.cursor_phys_hot_y < SWM_CURSOR_SIZE);

        /* Surface mode + extreme hotspots + SHM upload */
        int32_t hx = extreme_hots[i % (int)(sizeof(extreme_hots) / sizeof(extreme_hots[0]))];
        int32_t hy = extreme_hots[(i * 3 + 1) % (int)(sizeof(extreme_hots) / sizeof(extreme_hots[0]))];
        swm_cursor_set_surface(&s, &cur_surf, hx, hy);

        int32_t dim = shm_dims[i % (int)(sizeof(shm_dims) / sizeof(shm_dims[0]))];
        int32_t bs = bscales[i % (int)(sizeof(bscales) / sizeof(bscales[0]))];
        uint32_t fmt = (i % 2 == 0) ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
        swm_cursor_upload_shm(&s, big_shm, dim, dim, dim * 4, fmt, bs);
        assert(s.cursor_phys_hot_x >= 0 && s.cursor_phys_hot_x < SWM_CURSOR_SIZE);
        assert(s.cursor_phys_hot_y >= 0 && s.cursor_phys_hot_y < SWM_CURSOR_SIZE);

        /* Invalid SHM parameters must cleanly no-op without UB or OOB */
        swm_cursor_upload_shm(&s, NULL, 16, 16, 64, fmt, 1);
        swm_cursor_upload_shm(&s, big_shm, 0, 16, 64, fmt, 1);
        swm_cursor_upload_shm(&s, big_shm, 16, -1, 64, fmt, 1);
        swm_cursor_upload_shm(&s, big_shm, SWM_MAX_BUFFER_DIM + 1, 16, (SWM_MAX_BUFFER_DIM + 1) * 4, fmt, 1);
        swm_cursor_upload_shm(&s, big_shm, 16, 16, 60, fmt, 1);
        swm_cursor_upload_shm(&s, big_shm, 16, 16, -64, fmt, 1);

        swm_cursor_on_scale_change(&s);
        assert(s.cursor_phys_hot_x >= 0 && s.cursor_phys_hot_x < SWM_CURSOR_SIZE);
        assert(s.cursor_phys_hot_y >= 0 && s.cursor_phys_hot_y < SWM_CURSOR_SIZE);

        if (i % 7 == 0) {
            swm_cursor_hide(&s);
            assert(s.cursor_mode == SWM_CURSOR_HIDDEN);
            swm_cursor_on_scale_change(&s);
        }
    }

    free(big_shm);
    swm_layout_remove_view(&s.layout, &v1);
    swm_layout_remove_view(&s.layout, &v2);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    printf("[SOAK PASS] 200x output-scale (0.5..4.0), cursor re-rasterization & SHM uploads\n");
}

/* ---------- 3. 200x Session Lock / Unlock / Crash-Lock Soak ---------- */

struct lock_client_state {
    struct ext_session_lock_manager_v1 *mgr;
    struct ext_session_lock_v1 *lock;
    struct zwlr_screencopy_manager_v1 *sc_mgr;
    struct wl_output *output;
    int locked_events;
    int finished_events;
    int sc_failed_events;
};

static void sc_frame_buffer(void *d, struct zwlr_screencopy_frame_v1 *f,
                            uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride) {
    (void)d; (void)f; (void)fmt; (void)w; (void)h; (void)stride;
}
static void sc_frame_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) {
    (void)d; (void)f; (void)fl;
}
static void sc_frame_ready(void *d, struct zwlr_screencopy_frame_v1 *f,
                           uint32_t s_hi, uint32_t s_lo, uint32_t ns) {
    (void)d; (void)f; (void)s_hi; (void)s_lo; (void)ns;
}
static void sc_frame_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
    struct lock_client_state *st = d;
    (void)f;
    st->sc_failed_events++;
}
static void sc_frame_damage(void *d, struct zwlr_screencopy_frame_v1 *f,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void sc_frame_linux_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f,
                                  uint32_t fmt, uint32_t w, uint32_t h) {
    (void)d; (void)f; (void)fmt; (void)w; (void)h;
}
static void sc_frame_buffer_done(void *d, struct zwlr_screencopy_frame_v1 *f) {
    (void)d; (void)f;
}

static const struct zwlr_screencopy_frame_v1_listener sc_frame_listener = {
    .buffer = sc_frame_buffer,
    .flags = sc_frame_flags,
    .ready = sc_frame_ready,
    .failed = sc_frame_failed,
    .damage = sc_frame_damage,
    .linux_dmabuf = sc_frame_linux_dmabuf,
    .buffer_done = sc_frame_buffer_done,
};

static void dummy_output_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wl_output_interface dummy_output_impl = {
    .release = dummy_output_release,
};

static void bind_dummy_output(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
    (void)data;
    uint32_t v = version > 4 ? 4 : version;
    struct wl_resource *r = wl_resource_create(client, &wl_output_interface, (int)v, id);
    if (r) wl_resource_set_implementation(r, &dummy_output_impl, NULL, NULL);
}

static void lock_client_on_locked(void *data, struct ext_session_lock_v1 *lock) {
    struct lock_client_state *st = data;
    (void)lock;
    st->locked_events++;
}

static void lock_client_on_finished(void *data, struct ext_session_lock_v1 *lock) {
    struct lock_client_state *st = data;
    (void)lock;
    st->finished_events++;
}

static const struct ext_session_lock_v1_listener lock_client_listener = {
    .locked = lock_client_on_locked,
    .finished = lock_client_on_finished,
};

static void lock_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    struct lock_client_state *st = data;
    if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        st->mgr = wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        uint32_t v = version > 3 ? 3 : version;
        st->sc_mgr = wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, v);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        uint32_t v = version > 4 ? 4 : version;
        st->output = wl_registry_bind(reg, name, &wl_output_interface, v);
    }
}

static void lock_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener lock_reg_listener = {
    .global = lock_reg_global,
    .global_remove = lock_reg_remove,
};

static void pump_wayland(struct wl_display *srv_dpy, struct wl_event_loop *loop,
                         struct wl_display *cli_dpy) {
    for (int step = 0; step < 3; step++) {
        if (cli_dpy) wl_display_flush(cli_dpy);
        wl_event_loop_dispatch(loop, 0);
        wl_display_flush_clients(srv_dpy);
        if (cli_dpy) {
            if (wl_display_prepare_read(cli_dpy) == 0) {
                wl_display_read_events(cli_dpy);
            }
            wl_display_dispatch_pending(cli_dpy);
        }
    }
}

static struct wl_display *connect_lock_client(struct wl_display *srv_dpy,
                                              struct wl_event_loop *loop,
                                              struct lock_client_state *st,
                                              struct wl_registry **out_reg) {
    memset(st, 0, sizeof(*st));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    struct wl_client *wc = wl_client_create(srv_dpy, sv[0]);
    assert(wc != NULL);
    struct wl_display *cdpy = wl_display_connect_to_fd(sv[1]);
    assert(cdpy != NULL);
    struct wl_registry *reg = wl_display_get_registry(cdpy);
    assert(reg != NULL);
    wl_registry_add_listener(reg, &lock_reg_listener, st);
    pump_wayland(srv_dpy, loop, cdpy);
    assert(st->mgr != NULL);
    *out_reg = reg;
    return cdpy;
}

static void soak_session_lock_unlock_crash(void) {
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.0);
    assert(swm_data_device_init(&s));
    assert(swm_protocols_ext_init(&s));
    assert(swm_text_input_init(&s));
    s.output_global = wl_global_create(s.display, &wl_output_interface, 4, &s, bind_dummy_output);
    assert(s.output_global != NULL);

    struct swm_surface dnd_origin = { 0 };
    struct swm_surface dnd_target = { 0 };
    struct swm_surface ime_surf = { 0 };
    struct swm_view dummy_view = { .mapped = true };

    for (int i = 0; i < 200; i++) {
        /* Arm active DnD, IME focus, overview, drag, and hotkeys before lock */
        s.dnd_origin = &dnd_origin;
        s.dnd_focus_surface = &dnd_target;
        s.dnd_accepted = true;
        s.dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        s.show_hotkeys = true;
        s.drag_view = &dummy_view;
        s.drag_mode = SWM_DRAG_MOVE;
        swm_layout_set_overview(&s.layout, true);
        swm_text_input_set_focus(&s, &ime_surf);
        assert(s.text_input_focus == &ime_surf);
        assert(swm_dnd_is_active(&s));
        assert(swm_data_control_can_deliver(&s));

        struct lock_client_state st1;
        struct wl_registry *reg1 = NULL;
        struct wl_display *c1 = connect_lock_client(s.display, s.loop, &st1, &reg1);

        st1.lock = ext_session_lock_manager_v1_lock(st1.mgr);
        assert(st1.lock != NULL);
        ext_session_lock_v1_add_listener(st1.lock, &lock_client_listener, &st1);
        pump_wayland(s.display, s.loop, c1);

        /* Verify lock invariants: fail-closed, DnD cancelled, IME deactivated, data-control blocked */
        assert(st1.locked_events == 1 && st1.finished_events == 0);
        assert(s.session_lock_active);
        assert(s.session_lock_res != NULL);
        assert(!swm_dnd_is_active(&s));
        assert(s.dnd_origin == NULL && s.dnd_focus_surface == NULL);
        assert(!swm_data_control_can_deliver(&s));
        assert(s.text_input_focus == NULL);
        assert(!s.show_hotkeys);
        assert(s.drag_view == NULL && s.drag_mode == SWM_DRAG_NONE);
        assert(!s.layout.overview_active);
        assert(wl_list_empty(&s.screencopy_pending));

        /* Screencopy attempt while locked must immediately fail */
        assert(st1.sc_mgr != NULL && st1.output != NULL);
        struct zwlr_screencopy_frame_v1 *scf =
            zwlr_screencopy_manager_v1_capture_output(st1.sc_mgr, 1, st1.output);
        assert(scf != NULL);
        zwlr_screencopy_frame_v1_add_listener(scf, &sc_frame_listener, &st1);
        pump_wayland(s.display, s.loop, c1);
        assert(st1.sc_failed_events == 1);
        zwlr_screencopy_frame_v1_destroy(scf);

        /* Focusing IME while locked must be refused */
        swm_text_input_set_focus(&s, &ime_surf);
        assert(s.text_input_focus == NULL);

        /* Concurrent second locker must receive finished (never locked) */
        if (i % 4 == 0) {
            struct lock_client_state st2;
            struct wl_registry *reg2 = NULL;
            struct wl_display *c2 = connect_lock_client(s.display, s.loop, &st2, &reg2);
            st2.lock = ext_session_lock_manager_v1_lock(st2.mgr);
            ext_session_lock_v1_add_listener(st2.lock, &lock_client_listener, &st2);
            pump_wayland(s.display, s.loop, c2);
            assert(st2.locked_events == 0 && st2.finished_events == 1);
            ext_session_lock_v1_destroy(st2.lock);
            ext_session_lock_manager_v1_destroy(st2.mgr);
            if (st2.sc_mgr) zwlr_screencopy_manager_v1_destroy(st2.sc_mgr);
            if (st2.output) wl_output_release(st2.output);
            wl_registry_destroy(reg2);
            pump_wayland(s.display, s.loop, c2);
            wl_display_disconnect(c2);
            wl_event_loop_dispatch(s.loop, 0);
        }

        if (i % 2 == 0) {
            /* Clean unlock_and_destroy */
            ext_session_lock_v1_unlock_and_destroy(st1.lock);
            ext_session_lock_manager_v1_destroy(st1.mgr);
            zwlr_screencopy_manager_v1_destroy(st1.sc_mgr);
            wl_output_release(st1.output);
            wl_registry_destroy(reg1);
            pump_wayland(s.display, s.loop, c1);

            assert(!s.session_lock_active);
            assert(s.session_lock_res == NULL);
            assert(swm_data_control_can_deliver(&s));

            wl_display_disconnect(c1);
            wl_event_loop_dispatch(s.loop, 0);
        } else {
            /* Crash-lock: client disconnects WITHOUT calling unlock_and_destroy */
            ext_session_lock_v1_destroy(st1.lock);
            ext_session_lock_manager_v1_destroy(st1.mgr);
            zwlr_screencopy_manager_v1_destroy(st1.sc_mgr);
            wl_output_release(st1.output);
            wl_registry_destroy(reg1);
            wl_display_disconnect(c1);
            wl_event_loop_dispatch(s.loop, 0);

            /* MUST remain fail-closed! */
            assert(s.session_lock_active);
            assert(s.session_lock_res == NULL);
            assert(!swm_data_control_can_deliver(&s));
            swm_text_input_set_focus(&s, &ime_surf);
            assert(s.text_input_focus == NULL);

            /* Reset lock state for next soak iteration */
            s.session_lock_active = false;
        }
    }

    wl_display_destroy(s.display);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    printf("[SOAK PASS] 200x session lock/unlock/crash-lock cycles (fail-closed, DnD/IME/screencopy)\n");
}

/* ---------- 4. 200x IPC Socket Bursts & Malformed/Oversized Payloads ---------- */

static int g_soak_ipc_actions = 0;

static bool soak_ipc_on_action(struct swm_server *s, const char *action, const char *arg) {
    (void)arg;
    g_soak_ipc_actions++;
    if (strcmp(action, "focus-workspace") == 0) {
        return swm_layout_focus_workspace(&s->layout, 0);
    }
    if (strcmp(action, "focus-column") == 0) {
        return swm_layout_focus_column(&s->layout, 0);
    }
    return false;
}

static int connect_unix_nonblock(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

static void soak_ipc_bursts_and_malformed(void) {
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 1920.0, 1080.0, 1.5);

    char long_title[400];
    memset(long_title, 'X', sizeof(long_title) - 1);
    long_title[0] = '"';
    long_title[1] = '\\';
    long_title[2] = '\x07';
    long_title[sizeof(long_title) - 1] = '\0';

    struct swm_view v1 = { .mapped = true, .app_id = "foot", .title = long_title };
    struct swm_view v2 = { .mapped = true, .app_id = "firefox", .title = "Line1\nLine2\tTab" };
    swm_layout_add_view(&s.layout, &v1);
    swm_layout_add_view(&s.layout, &v2);

    char sock_path[108];
    snprintf(sock_path, sizeof(sock_path), "/tmp/wls_wm_soak_ipc_%d.sock", (int)getpid());
    unlink(sock_path);
    assert(swm_ipc_init(&s, sock_path, soak_ipc_on_action));

    /* Persistent subscriber */
    int sub_fd = connect_unix_nonblock(sock_path);
    wl_event_loop_dispatch(s.loop, 0);
    assert(send(sub_fd, "subscribe\n", 10, MSG_NOSIGNAL) == 10);
    wl_event_loop_dispatch(s.loop, 0);
    char drain[8192];
    ssize_t sn = recv(sub_fd, drain, sizeof(drain) - 1, MSG_DONTWAIT);
    assert(sn > 10);

    char huge[6000];
    memset(huge, 'A', sizeof(huge));

    g_soak_ipc_actions = 0;
    for (int i = 0; i < 200; i++) {
        int cfd = connect_unix_nonblock(sock_path);
        wl_event_loop_dispatch(s.loop, 0);

        char resp[8192];
        switch (i % 5) {
        case 0: {
            /* Valid get-state + get-windows burst */
            const char *cmd = "get-state\nget-windows\n";
            assert(send(cfd, cmd, strlen(cmd), MSG_NOSIGNAL) == (ssize_t)strlen(cmd));
            wl_event_loop_dispatch(s.loop, 0);
            ssize_t rn = recv(cfd, resp, sizeof(resp) - 1, MSG_DONTWAIT);
            assert(rn > 20);
            resp[rn] = '\0';
            assert(strstr(resp, "\"type\":\"state\"") != NULL);
            assert(strstr(resp, "\"app_id\":\"foot\"") != NULL);
            break;
        }
        case 1: {
            /* Valid + unknown actions */
            const char *cmd = "action focus-workspace 0\naction focus-column 0\naction bogus\naction \n";
            assert(send(cfd, cmd, strlen(cmd), MSG_NOSIGNAL) == (ssize_t)strlen(cmd));
            wl_event_loop_dispatch(s.loop, 0);
            ssize_t rn = recv(cfd, resp, sizeof(resp) - 1, MSG_DONTWAIT);
            assert(rn > 10);
            resp[rn] = '\0';
            assert(strstr(resp, "{\"ok\":true}") != NULL);
            assert(strstr(resp, "{\"ok\":false") != NULL);
            break;
        }
        case 2: {
            /* Malformed / control / embedded-NUL / empty lines */
            const char payload[] = "\n   \n\x01\x02\x03\nget-state\0garbage\nnonsense\n";
            assert(send(cfd, payload, sizeof(payload) - 1, MSG_NOSIGNAL) > 0);
            wl_event_loop_dispatch(s.loop, 0);
            (void)recv(cfd, resp, sizeof(resp) - 1, MSG_DONTWAIT);
            break;
        }
        case 3: {
            /* Oversized line without newline (> SWM_IPC_BUF_CAP=4096) -> server disconnects */
            (void)send(cfd, huge, sizeof(huge), MSG_NOSIGNAL);
            wl_event_loop_dispatch(s.loop, 0);
            wl_event_loop_dispatch(s.loop, 0);
            char tmp[16];
            ssize_t rn = recv(cfd, tmp, sizeof(tmp), MSG_DONTWAIT);
            /* Expect EOF (0) or ECONNRESET */
            assert(rn == 0 || (rn < 0 && (errno == ECONNRESET || errno == EAGAIN)));
            break;
        }
        case 4: {
            /* Fragmented command across two writes */
            assert(send(cfd, "get-", 4, MSG_NOSIGNAL) == 4);
            wl_event_loop_dispatch(s.loop, 0);
            assert(send(cfd, "state\n", 6, MSG_NOSIGNAL) == 6);
            wl_event_loop_dispatch(s.loop, 0);
            ssize_t rn = recv(cfd, resp, sizeof(resp) - 1, MSG_DONTWAIT);
            assert(rn > 10);
            resp[rn] = '\0';
            assert(strstr(resp, "\"type\":\"state\"") != NULL);
            break;
        }
        }

        close(cfd);
        wl_event_loop_dispatch(s.loop, 0);

        /* Mark dirty and flush subscriber */
        swm_layout_focus_dir(&s.layout, (i % 2 == 0) ? 1 : -1);
        swm_ipc_mark_dirty(&s);
        swm_ipc_flush(&s);
        while (recv(sub_fd, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
    }

    /* Also verify exceeding SWM_MAX_IPC_CLIENTS (32) fails gracefully without leaking */
    int extra[36];
    for (int i = 0; i < 36; i++) {
        extra[i] = connect_unix_nonblock(sock_path);
        wl_event_loop_dispatch(s.loop, 0);
    }
    for (int i = 0; i < 36; i++) {
        close(extra[i]);
    }
    wl_event_loop_dispatch(s.loop, 0);

    close(sub_fd);
    swm_ipc_finish(&s);
    wl_display_destroy(s.display);
    swm_layout_remove_view(&s.layout, &v1);
    swm_layout_remove_view(&s.layout, &v2);
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    unlink(sock_path);
    printf("[SOAK PASS] 200x IPC bursts, subscriber flushes, malformed & oversized payloads\n");
}

/* ---------- 5. 200x Config Reload Cycles (Valid + Invalid, Zero Leaks) ---------- */

static void soak_config_reload_cycles(void) {
    char cfg_path[128];
    snprintf(cfg_path, sizeof(cfg_path), "/tmp/wls_wm_soak_cfg_%d.conf", (int)getpid());

    struct swm_config cfg;
    swm_config_init_defaults(&cfg);

    struct swm_layout l;
    swm_layout_init(&l, 1920.0, 1080.0, 1.0);

    static const char *const invalid_cfgs[] = {
        "resolution = 10x10\n",
        "scale = 9.9\n",
        "backend = smoke\n",
        "vrr = maybe\n",
        "unknown_directive = 123\n",
        "line_without_equals_sign\n",
        "bind = Mod+F1, output-scale -2.0\n",
        "edge = nowhere, toggle-overview\n",
        "rule = invalid_rule_token\n",
        "exec = \n",
    };

    for (int i = 0; i < 200; i++) {
        /* Write a valid config exercising every heap-allocated field */
        FILE *f = fopen(cfg_path, "w");
        assert(f != NULL);
        fprintf(f,
                "backend = auto\n"
                "output = DP-%d\n"
                "vrr = auto\n"
                "direct_scanout = true\n"
                "natural_scroll = %s\n"
                "tap_to_click = true\n"
                "accel_speed = 0.25\n"
                "xkb_layout = us,br\n"
                "xkb_variant = ,abnt2\n"
                "xkb_options = grp:alt_shift_toggle\n"
                "repeat_rate = %d\n"
                "repeat_delay = 250\n"
                "resolution = 2560x1440@%d\n"
                "scale = %.2f\n"
                "mod = super+ctrl\n"
                "center_mode = on-overflow\n"
                "widths = 33%%, 50%%, 67%%, 100%%\n"
                "edge_dwell_ms = 120\n"
                "exec = wls-topbar\n"
                "exec = swayidle -w\n"
                "rule = app_id:firefox, width=67%%, workspace=1\n"
                "rule = title:Picture-in-Picture, floating=true, sticky=true, width=480px, height=270px\n"
                "edge = top-left, toggle-overview\n"
                "bind = Mod+Return, spawn wls-term\n"
                "bind = Mod+F2, output-scale 1.5\n"
                "bind = Mod+F3, switch-output DP-1\n",
                (i % 4) + 1,
                (i % 2 == 0) ? "true" : "false",
                25 + (i % 40),
                60 + (i % 2) * 60,
                1.0 + (double)(i % 5) * 0.25);
        fclose(f);

        if (i == 0) {
            assert(swm_config_load_file(&cfg, cfg_path));
        } else {
            assert(swm_config_reload(&cfg));
        }
        swm_layout_apply_config(&l, &cfg);
        assert(cfg.bind_count == 3);
        assert(cfg.rule_count == 2);
        assert(cfg.autostart_count == 2);

        /* Overwrite with invalid config and reload -> must fail cleanly & preserve previous config */
        f = fopen(cfg_path, "w");
        assert(f != NULL);
        fputs(invalid_cfgs[i % (int)(sizeof(invalid_cfgs) / sizeof(invalid_cfgs[0]))], f);
        fclose(f);

        assert(!swm_config_reload(&cfg));
        assert(cfg.bind_count == 3);
        assert(cfg.rule_count == 2);
        assert(cfg.autostart_count == 2);
        assert(cfg.output_name != NULL);
    }

    assert(!swm_config_load_file(&cfg, "/tmp/nonexistent_wls_wm_soak_404.conf"));

    swm_layout_finish(&l);
    swm_config_free(&cfg);
    unlink(cfg_path);
    printf("[SOAK PASS] 200x config reload cycles (valid + invalid, zero leaks)\n");
}

/* ---------- 6. Screencopy, Text-Input & Frame Pacing Edge Stress ---------- */

static int g_soak_timer_fires = 0;

static int on_soak_frame_timer(void *data) {
    struct swm_server *s = data;
    s->frame_timer_armed = false;
    g_soak_timer_fires++;
    return 0;
}

static void soak_protocol_and_pacing_edges(void) {
    /* 6a. swm_screencopy_can_queue stress (200 cycles) */
    struct swm_server s;
    memset(&s, 0, sizeof(s));
    wl_list_init(&s.screencopy_pending);
    assert(!swm_screencopy_can_queue(NULL));

    struct wl_list nodes[SWM_MAX_SCREENCOPY_PENDING];
    for (int iter = 0; iter < 200; iter++) {
        for (int j = 0; j < SWM_MAX_SCREENCOPY_PENDING; j++) {
            assert(swm_screencopy_can_queue(&s));
            wl_list_insert(s.screencopy_pending.prev, &nodes[j]);
        }
        assert(!swm_screencopy_can_queue(&s));
        int rem = (int)rng_u32(SWM_MAX_SCREENCOPY_PENDING);
        wl_list_remove(&nodes[rem]);
        assert(swm_screencopy_can_queue(&s));
        wl_list_insert(s.screencopy_pending.prev, &nodes[rem]);
        assert(!swm_screencopy_can_queue(&s));
        for (int j = 0; j < SWM_MAX_SCREENCOPY_PENDING; j++) {
            wl_list_remove(&nodes[j]);
        }
        assert(wl_list_empty(&s.screencopy_pending));
        assert(swm_screencopy_can_queue(&s));
    }

    /* 6b. swm_screencopy_blend_cursor edge/clipped/extreme coordinate stress */
    const uint32_t cap_w = 32u, cap_h = 32u;
    uint32_t *fb = calloc((size_t)cap_w * cap_h, sizeof(uint32_t));
    uint32_t *cur = calloc(SWM_CURSOR_SIZE * SWM_CURSOR_SIZE, sizeof(uint32_t));
    assert(fb && cur);
    for (size_t i = 0; i < SWM_CURSOR_SIZE * SWM_CURSOR_SIZE; i++) {
        if (i % 3 == 0) cur[i] = 0xFFFFFFFFu;
        else if (i % 3 == 1) cur[i] = 0x80406080u;
        else cur[i] = 0x00000000u;
    }

    static const int32_t edge_coords[] = {
        INT32_MIN, INT32_MIN + 1, -10000, -SWM_CURSOR_SIZE, -SWM_CURSOR_SIZE + 1,
        -1, 0, 1, 15, 31, 32, 99, 100, 131, 132, 10000, INT32_MAX - 1, INT32_MAX
    };
    size_t nc = sizeof(edge_coords) / sizeof(edge_coords[0]);
    for (size_t ix = 0; ix < nc; ix++) {
        for (size_t iy = 0; iy < nc; iy++) {
            memset(fb, 0x22, (size_t)cap_w * cap_h * sizeof(uint32_t));
            swm_screencopy_blend_cursor(fb, cap_w * 4u, 100u, 100u, cap_w, cap_h,
                                        cur, edge_coords[ix], edge_coords[iy]);
        }
    }
    /* Degenerate / guard cases */
    swm_screencopy_blend_cursor(NULL, cap_w * 4u, 0, 0, cap_w, cap_h, cur, 0, 0);
    swm_screencopy_blend_cursor(fb, cap_w * 4u, 0, 0, cap_w, cap_h, NULL, 0, 0);
    swm_screencopy_blend_cursor(fb, cap_w * 4u, 0, 0, 0, cap_h, cur, 0, 0);
    swm_screencopy_blend_cursor(fb, cap_w * 4u - 4u, 0, 0, cap_w, cap_h, cur, 0, 0);
    free(fb);
    free(cur);

    /* 6c. swm_text_input_clamp_offset stress */
    static const int32_t test_offs[] = {
        INT32_MIN, -1000, -1, 0, 1, 5, 100, 4095, 4096, 4097, INT32_MAX
    };
    static const size_t test_lens[] = { 0, 1, 5, 100, 4096, 65535 };
    for (size_t i = 0; i < sizeof(test_offs) / sizeof(test_offs[0]); i++) {
        for (size_t j = 0; j < sizeof(test_lens) / sizeof(test_lens[0]); j++) {
            uint32_t clamped = swm_text_input_clamp_offset(test_offs[i], test_lens[j]);
            assert((size_t)clamped <= test_lens[j]);
            if (test_offs[i] <= 0) {
                assert(clamped == 0u);
            } else if ((size_t)test_offs[i] >= test_lens[j]) {
                assert((size_t)clamped == test_lens[j]);
            } else {
                assert(clamped == (uint32_t)test_offs[i]);
            }
        }
    }

    /* 6d. swm_pacing_schedule_redraw & frame_done_only deferred/wake cycles (200x) */
    s.display = wl_display_create();
    assert(s.display != NULL);
    s.loop = wl_display_get_event_loop(s.display);
    s.frame_timer = wl_event_loop_add_timer(s.loop, on_soak_frame_timer, &s);
    assert(s.frame_timer != NULL);

    struct swm_backend mock_be;
    memset(&mock_be, 0, sizeof(mock_be));
    mock_be.server = &s;
    mock_be.is_drm = true;
    s.backend = &mock_be;

    static const int hz_table[] = { 0, 30, 60, 120, 240, 500 };
    g_soak_timer_fires = 0;

    for (int i = 0; i < 200; i++) {
        s.config.output_hz = hz_table[i % (int)(sizeof(hz_table) / sizeof(hz_table[0]))];
        s.host_frame_pending = (i % 5 == 0);
        s.needs_redraw = false;
        s.frame_done_pending = false;
        s.frame_timer_armed = false;

        /* Latch while deferred (DPMS off / inactive VT) */
        mock_be.present_deferred = true;
        if (i % 2 == 0) {
            swm_pacing_schedule_redraw(&s);
            assert(s.needs_redraw && !s.frame_timer_armed);
        } else {
            swm_pacing_schedule_frame_done_only(&s);
            assert(s.frame_done_pending && !s.frame_timer_armed);
        }

        /* Wake: MUST arm timer even though needs_redraw/frame_done_pending was already true */
        mock_be.present_deferred = false;
        if (i % 2 == 0) {
            swm_pacing_schedule_redraw(&s);
        } else {
            swm_pacing_schedule_frame_done_only(&s);
        }
        assert(s.frame_timer_armed);

        /* Disarm immediately via timer update to keep 200 cycles fast, while actually dispatching
         * every 20th cycle to verify real timer firing */
        if (i % 20 == 0) {
            int before = g_soak_timer_fires;
            s.host_frame_pending = false;
            wl_event_source_timer_update(s.frame_timer, 1);
            wl_event_loop_dispatch(s.loop, 50);
            assert(g_soak_timer_fires == before + 1);
            assert(!s.frame_timer_armed);
        } else {
            wl_event_source_timer_update(s.frame_timer, 0);
            s.frame_timer_armed = false;
        }
    }
    assert(g_soak_timer_fires == 10);

    wl_event_source_remove(s.frame_timer);
    wl_display_destroy(s.display);
    printf("[SOAK PASS] screencopy queue/blend edges, text-input clamp & 200x pacing deferred/wake\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    soak_window_lifecycle_and_workspaces();
    soak_output_scale_and_cursor();
    soak_session_lock_unlock_crash();
    soak_ipc_bursts_and_malformed();
    soak_config_reload_cycles();
    soak_protocol_and_pacing_edges();
    printf("All wls-wm ASan+UBSan soak tests passed!\n");
    return 0;
}
