#include "server.h"
#include "cursor-shape-v1-server-protocol.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

/* Minimal stubs matching test_core.c for standalone non-Vulkan linking */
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
bool swm_seat_client_has_keyboard_focus(struct swm_server *s, struct wl_client *c) {
    (void)s; (void)c; return false;
}
bool swm_seat_client_has_pointer_focus(struct swm_server *s, struct wl_client *c) {
    (void)s; (void)c; return false;
}
struct wl_resource *swm_seat_active_ptr_surface_res(struct swm_server *s) {
    (void)s; return NULL;
}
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

/* ---------- Timing & statistics helpers ---------- */

static volatile uint64_t g_sink_u64 = 0;
static volatile double g_sink_f64 = 0.0;

static inline uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

struct bench_stats {
    double min_ns;
    double median_ns;
    double mean_ns;
    double p99_ns;
};

static struct bench_stats compute_stats(double *samples, size_t n) {
    struct bench_stats st = { 0.0, 0.0, 0.0, 0.0 };
    if (n == 0) return st;

    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += samples[i];
    }
    qsort(samples, n, sizeof(double), cmp_double);

    st.min_ns = samples[0];
    st.mean_ns = sum / (double)n;
    if (n % 2 == 0) {
        st.median_ns = 0.5 * (samples[n / 2 - 1] + samples[n / 2]);
    } else {
        st.median_ns = samples[n / 2];
    }
    size_t p99_idx = (size_t)ceil(0.99 * (double)n);
    if (p99_idx > 0) p99_idx--;
    if (p99_idx >= n) p99_idx = n - 1;
    st.p99_ns = samples[p99_idx];
    return st;
}

/* ---------- 1. Critically-damped spring physics ---------- */

static void bench_spring_step(void) {
    enum { WARMUP = 50, SAMPLES = 500, BATCH = 2000 };
    double samples[SAMPLES];
    struct swm_spring sp;
    swm_spring_init(&sp, 0.0, 800.0, 1.0, 0.05);

    double target = 1280.0;
    swm_spring_set_target(&sp, target);

    for (int w = 0; w < WARMUP; w++) {
        for (int b = 0; b < BATCH; b++) {
            if (!swm_spring_step(&sp, 1.0 / 120.0)) {
                target = (target > 640.0) ? 0.0 : 1280.0;
                swm_spring_set_target(&sp, target);
            }
        }
    }

    for (int s = 0; s < SAMPLES; s++) {
        /* Keep spring active throughout the entire timed batch */
        sp.pos = 0.0;
        sp.vel = 0.0;
        sp.target = 1000000.0;
        sp.active = true;
        double acc = 0.0;

        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < BATCH; b++) {
            swm_spring_step(&sp, 1.0 / 120.0);
            acc += sp.pos;
            if (!sp.active) {
                sp.pos = 0.0;
                sp.vel = 0.0;
                sp.target = 1000000.0;
                sp.active = true;
            }
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_f64 += acc;
        samples[s] = (double)(t1 - t0) / (double)BATCH;
    }

    struct bench_stats st = compute_stats(samples, SAMPLES);
    double m_ticks_per_sec = 1000.0 / st.median_ns;
    printf("[BENCH] spring_step (critically damped, %d samples x %d ticks):\n", SAMPLES, BATCH);
    printf("        median = %.2f ns/tick (%.2f M ticks/s) | mean = %.2f ns | min = %.2f ns | p99 = %.2f ns\n",
           st.median_ns, m_ticks_per_sec, st.mean_ns, st.min_ns, st.p99_ns);
}

/* ---------- 2. Scrollable strip layout reflow ---------- */

static void bench_layout_reflow_n(int n_windows) {
    enum { WARMUP = 40, SAMPLES = 400, BATCH = 64 };
    double samples[SAMPLES];

    struct swm_layout l;
    swm_layout_init(&l, 2560.0, 1440.0, 1.5);

    struct swm_view *views = calloc((size_t)n_windows, sizeof(*views));
    assert(views != NULL);
    for (int i = 0; i < n_windows; i++) {
        views[i].id = (uint32_t)(i + 1);
        views[i].mapped = true;
        swm_layout_add_view(&l, &views[i]);
    }

    for (int w = 0; w < WARMUP; w++) {
        swm_layout_recompute(&l);
    }

    for (int s = 0; s < SAMPLES; s++) {
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < BATCH; b++) {
            swm_layout_recompute(&l);
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_f64 += views[n_windows - 1].x;
        samples[s] = (double)(t1 - t0) / (double)BATCH;
    }

    struct bench_stats st = compute_stats(samples, SAMPLES);
    printf("[BENCH] layout_recompute (%3d windows, 2560x1440@1.5x, %d samples x %d):\n",
           n_windows, SAMPLES, BATCH);
    printf("        median = %.3f us/reflow | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st.median_ns / 1000.0, st.mean_ns / 1000.0, st.min_ns / 1000.0, st.p99_ns / 1000.0);

    for (int i = 0; i < n_windows; i++) {
        swm_layout_remove_view(&l, &views[i]);
    }
    swm_layout_finish(&l);
    free(views);
}

/* ---------- 3. Hit-testing (swm_layout_view_at, 50 windows) ---------- */

static void bench_layout_view_at(void) {
    enum { N_WIN = 50, WARMUP = 50, SAMPLES = 500, BATCH = 1000 };
    double samples[SAMPLES];

    struct swm_layout l;
    swm_layout_init(&l, 2560.0, 1440.0, 1.5);

    struct swm_view *views = calloc(N_WIN, sizeof(*views));
    assert(views != NULL);
    for (int i = 0; i < N_WIN; i++) {
        views[i].id = (uint32_t)(i + 1);
        views[i].mapped = true;
        swm_layout_add_view(&l, &views[i]);
    }

    /* Snap camera to the middle of the 50-window strip (around window 25) */
    swm_layout_focus_column(&l, N_WIN / 2);
    swm_spring_snap(&l.active_ws->cam_x, l.active_ws->cam_x.target);
    swm_spring_snap(&l.cam_y, l.cam_y.target);
    swm_spring_snap(&l.overview_zoom, 1.0);

    double qx[8] = { 200.0, 640.0, 1000.0, 1280.0, 1600.0, 1920.0, 2200.0, 2450.0 };
    double qy[8] = { 200.0, 400.0,  600.0,  720.0,  840.0, 1000.0, 1180.0, 1320.0 };

    uint64_t hits = 0;
    for (int w = 0; w < WARMUP; w++) {
        for (int b = 0; b < BATCH; b++) {
            double sx = 0.0, sy = 0.0;
            struct swm_view *v = swm_layout_view_at(&l, qx[b & 7], qy[b & 7], &sx, &sy);
            if (v) hits += v->id;
        }
    }

    for (int s = 0; s < SAMPLES; s++) {
        uint64_t local_hits = 0;
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < BATCH; b++) {
            double sx = 0.0, sy = 0.0;
            struct swm_view *v = swm_layout_view_at(&l, qx[b & 7], qy[b & 7], &sx, &sy);
            if (v) local_hits += v->id;
        }
        uint64_t t1 = now_monotonic_ns();
        hits += local_hits;
        samples[s] = (double)(t1 - t0) / (double)BATCH;
    }
    g_sink_u64 += hits;

    struct bench_stats st = compute_stats(samples, SAMPLES);
    double m_qps = 1000.0 / st.median_ns;
    printf("[BENCH] layout_view_at (%d windows, mid-strip, %d samples x %d queries):\n",
           N_WIN, SAMPLES, BATCH);
    printf("        median = %.2f ns/query (%.2f M queries/s) | mean = %.2f ns | min = %.2f ns | p99 = %.2f ns\n",
           st.median_ns, m_qps, st.mean_ns, st.min_ns, st.p99_ns);

    for (int i = 0; i < N_WIN; i++) {
        swm_layout_remove_view(&l, &views[i]);
    }
    swm_layout_finish(&l);
    free(views);
}

/* ---------- 4. IPC JSON formatting & live Unix socket round-trip ---------- */

static void bench_ipc(void) {
    enum { N_WIN = 50, WARMUP = 40, SAMPLES = 400 };
    double samples[SAMPLES];

    struct swm_server s;
    memset(&s, 0, sizeof(s));
    swm_config_init_defaults(&s.config);
    swm_layout_init(&s.layout, 2560.0, 1440.0, 1.5);

    struct swm_view *views = calloc(N_WIN, sizeof(*views));
    char (*app_ids)[32] = calloc(N_WIN, 32);
    char (*titles)[64] = calloc(N_WIN, 64);
    assert(views && app_ids && titles);

    for (int i = 0; i < N_WIN; i++) {
        snprintf(app_ids[i], 32, "org.example.app-%02d", i);
        snprintf(titles[i], 64, "Document #%02d — \"wls-wm\" Workspace", i);
        views[i].id = (uint32_t)(i + 1);
        views[i].mapped = true;
        views[i].app_id = app_ids[i];
        views[i].title = titles[i];
        swm_layout_add_view(&s.layout, &views[i]);
    }
    swm_layout_recompute(&s.layout);

    /* 4a. swm_ipc_format_state (50 windows) */
    char state_buf[16384];
    size_t state_len = 0;
    enum { STATE_BATCH = 64 };
    for (int w = 0; w < WARMUP; w++) {
        state_len = swm_ipc_format_state(&s, state_buf, sizeof(state_buf));
    }
    for (int i = 0; i < SAMPLES; i++) {
        size_t total = 0;
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < STATE_BATCH; b++) {
            total += swm_ipc_format_state(&s, state_buf, sizeof(state_buf));
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += total;
        samples[i] = (double)(t1 - t0) / (double)STATE_BATCH;
    }
    struct bench_stats st_state = compute_stats(samples, SAMPLES);
    printf("[BENCH] ipc_format_state (%d windows, %zu B output, %d samples x %d):\n",
           N_WIN, state_len, SAMPLES, STATE_BATCH);
    printf("        median = %.3f us/format | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_state.median_ns / 1000.0, st_state.mean_ns / 1000.0,
           st_state.min_ns / 1000.0, st_state.p99_ns / 1000.0);

    /* 4b. swm_ipc_format_windows (50 windows) */
    char wins_buf[65536];
    size_t wins_len = 0;
    enum { WINS_BATCH = 16 };
    for (int w = 0; w < WARMUP; w++) {
        wins_len = swm_ipc_format_windows(&s, wins_buf, sizeof(wins_buf));
    }
    assert(wins_len > 100 && wins_buf[0] == '[' && wins_buf[wins_len - 2] == ']');
    for (int i = 0; i < SAMPLES; i++) {
        size_t total = 0;
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < WINS_BATCH; b++) {
            total += swm_ipc_format_windows(&s, wins_buf, sizeof(wins_buf));
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += total;
        samples[i] = (double)(t1 - t0) / (double)WINS_BATCH;
    }
    struct bench_stats st_wins = compute_stats(samples, SAMPLES);
    printf("[BENCH] ipc_format_windows (%d windows, %zu B output, %d samples x %d):\n",
           N_WIN, wins_len, SAMPLES, WINS_BATCH);
    printf("        median = %.3f us/format | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_wins.median_ns / 1000.0, st_wins.mean_ns / 1000.0,
           st_wins.min_ns / 1000.0, st_wins.p99_ns / 1000.0);

    /* 4c. Live Unix domain socket get-state round-trip */
    struct wl_display *dpy = wl_display_create();
    assert(dpy != NULL);
    s.display = dpy;
    s.loop = wl_display_get_event_loop(dpy);

    char sock_path[64];
    snprintf(sock_path, sizeof(sock_path), "/tmp/wls_wm_bench_%ld.sock", (long)getpid());
    unlink(sock_path);
    assert(swm_ipc_init(&s, sock_path, NULL));

    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(cfd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    assert(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    wl_event_loop_dispatch(s.loop, 0);

    const char req[] = "get-state\n";
    char resp[16384];
    enum { RTT_WARMUP = 50, RTT_SAMPLES = 1000 };
    double rtt_samples[RTT_SAMPLES];

    for (int i = 0; i < RTT_WARMUP + RTT_SAMPLES; i++) {
        uint64_t t0 = now_monotonic_ns();
        ssize_t wn = write(cfd, req, sizeof(req) - 1);
        assert(wn == (ssize_t)(sizeof(req) - 1));
        wl_event_loop_dispatch(s.loop, 0);
        size_t got = 0;
        while (got < sizeof(resp) - 1) {
            ssize_t rn = read(cfd, resp + got, sizeof(resp) - 1 - got);
            assert(rn > 0);
            got += (size_t)rn;
            if (resp[got - 1] == '\n') break;
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += got;
        if (i >= RTT_WARMUP) {
            rtt_samples[i - RTT_WARMUP] = (double)(t1 - t0);
        }
    }

    struct bench_stats st_rtt = compute_stats(rtt_samples, RTT_SAMPLES);
    printf("[BENCH] ipc_socket_get_state_rtt (live AF_UNIX, %d samples):\n", RTT_SAMPLES);
    printf("        median = %.3f us/rtt | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_rtt.median_ns / 1000.0, st_rtt.mean_ns / 1000.0,
           st_rtt.min_ns / 1000.0, st_rtt.p99_ns / 1000.0);

    close(cfd);
    swm_ipc_finish(&s);
    wl_display_destroy(dpy);
    unlink(sock_path);

    for (int i = 0; i < N_WIN; i++) {
        swm_layout_remove_view(&s.layout, &views[i]);
    }
    swm_layout_finish(&s.layout);
    swm_config_free(&s.config);
    free(views);
    free(app_ids);
    free(titles);
}

/* ---------- 5. Cursor rasterization & screencopy cursor alpha-blending ---------- */

static void bench_cursor_and_screencopy(void) {
    enum { WARMUP = 50, SAMPLES = 500, RAST_BATCH = 64, BLEND_BATCH = 64 };
    double samples[SAMPLES];

    uint32_t cursor_px[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE];
    int32_t hot_x = 0, hot_y = 0;

    /* 5a. Built-in cursor rasterization at 2x scale */
    for (int w = 0; w < WARMUP; w++) {
        swm_cursor_rasterize_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, 2,
                                   cursor_px, &hot_x, &hot_y);
    }

    for (int s = 0; s < SAMPLES; s++) {
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < RAST_BATCH; b++) {
            swm_cursor_rasterize_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, 2,
                                       cursor_px, &hot_x, &hot_y);
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += cursor_px[hot_y * SWM_CURSOR_SIZE + hot_x];
        samples[s] = (double)(t1 - t0) / (double)RAST_BATCH;
    }

    struct bench_stats st_rast = compute_stats(samples, SAMPLES);
    printf("[BENCH] cursor_rasterize_shape (default @ 2x, 64x64, %d samples x %d):\n",
           SAMPLES, RAST_BATCH);
    printf("        median = %.3f us/op | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_rast.median_ns / 1000.0, st_rast.mean_ns / 1000.0,
           st_rast.min_ns / 1000.0, st_rast.p99_ns / 1000.0);

    /* 5b. Screencopy cursor blending onto 1920x1080 ARGB8888 framebuffer */
    const uint32_t fb_w = 1920, fb_h = 1080;
    const uint32_t fb_stride = fb_w * 4u;
    uint32_t *fb = malloc((size_t)fb_stride * fb_h);
    assert(fb != NULL);
    for (size_t i = 0; i < (size_t)fb_w * fb_h; i++) {
        fb[i] = 0xFF1E222Au;
    }

    /* 5b-i. Built-in 2x arrow cursor (opaque + transparent pixels) */
    for (int w = 0; w < WARMUP; w++) {
        swm_screencopy_blend_cursor(fb, fb_stride, 0, 0, fb_w, fb_h,
                                    cursor_px, 960, 540);
    }
    for (int s = 0; s < SAMPLES; s++) {
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < BLEND_BATCH; b++) {
            swm_screencopy_blend_cursor(fb, fb_stride, 0, 0, fb_w, fb_h,
                                        cursor_px, 960, 540);
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += fb[540 * fb_w + 960];
        samples[s] = (double)(t1 - t0) / (double)BLEND_BATCH;
    }
    struct bench_stats st_blend_2x = compute_stats(samples, SAMPLES);
    printf("[BENCH] screencopy_blend_cursor (2x built-in arrow, 1920x1080, %d samples x %d):\n",
           SAMPLES, BLEND_BATCH);
    printf("        median = %.3f us/op | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_blend_2x.median_ns / 1000.0, st_blend_2x.mean_ns / 1000.0,
           st_blend_2x.min_ns / 1000.0, st_blend_2x.p99_ns / 1000.0);

    /* 5b-ii. Worst-case 64x64 semi-transparent cursor (alpha = 128 on every pixel) */
    uint32_t alpha_cursor[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE];
    for (size_t i = 0; i < SWM_CURSOR_SIZE * SWM_CURSOR_SIZE; i++) {
        alpha_cursor[i] = 0x80406080u;
    }
    for (int w = 0; w < WARMUP; w++) {
        swm_screencopy_blend_cursor(fb, fb_stride, 0, 0, fb_w, fb_h,
                                    alpha_cursor, 960, 540);
    }
    for (int s = 0; s < SAMPLES; s++) {
        uint64_t t0 = now_monotonic_ns();
        for (int b = 0; b < BLEND_BATCH; b++) {
            swm_screencopy_blend_cursor(fb, fb_stride, 0, 0, fb_w, fb_h,
                                        alpha_cursor, 960, 540);
        }
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += fb[540 * fb_w + 960];
        samples[s] = (double)(t1 - t0) / (double)BLEND_BATCH;
    }
    struct bench_stats st_blend_alpha = compute_stats(samples, SAMPLES);
    printf("[BENCH] screencopy_blend_cursor (64x64 semi-transparent alpha=128, %d samples x %d):\n",
           SAMPLES, BLEND_BATCH);
    printf("        median = %.3f us/op | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st_blend_alpha.median_ns / 1000.0, st_blend_alpha.mean_ns / 1000.0,
           st_blend_alpha.min_ns / 1000.0, st_blend_alpha.p99_ns / 1000.0);

    free(fb);
}

static void bench_config_load(void) {
    enum { WARMUP = 20, SAMPLES = 200 };
    double samples[SAMPLES];
    struct swm_config cfg;

    for (int w = 0; w < WARMUP; w++) {
        swm_config_init_defaults(&cfg);
        swm_config_load_file(&cfg, "config.conf");
        swm_config_free(&cfg);
    }
    for (int s = 0; s < SAMPLES; s++) {
        uint64_t t0 = now_monotonic_ns();
        swm_config_init_defaults(&cfg);
        bool ok = swm_config_load_file(&cfg, "config.conf");
        uint64_t t1 = now_monotonic_ns();
        g_sink_u64 += (uint64_t)ok + (uint64_t)cfg.bind_count;
        swm_config_free(&cfg);
        samples[s] = (double)(t1 - t0);
    }
    struct bench_stats st = compute_stats(samples, SAMPLES);
    printf("[BENCH] config_load_file (config.conf, %d samples):\n", SAMPLES);
    printf("        median = %.3f us/load | mean = %.3f us | min = %.3f us | p99 = %.3f us\n",
           st.median_ns / 1000.0, st.mean_ns / 1000.0,
           st.min_ns / 1000.0, st.p99_ns / 1000.0);
}

int main(void) {
    printf("=== wls-wm Benchmark Suite (CLOCK_MONOTONIC, -O2) ===\n");
    bench_spring_step();
    bench_layout_reflow_n(10);
    bench_layout_reflow_n(50);
    bench_layout_reflow_n(100);
    bench_layout_view_at();
    bench_ipc();
    bench_cursor_and_screencopy();
    bench_config_load();
    printf("=== Done (sink=%llu %.1f) ===\n",
           (unsigned long long)g_sink_u64, g_sink_f64);
    return 0;
}
