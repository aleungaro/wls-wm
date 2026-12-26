#define _GNU_SOURCE
#include "server.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-protocol.h>

#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"

/* ---------- Minimal Vulkan & Main Stubs ---------- */

static int g_defer_release_calls = 0;

void swm_schedule_redraw(struct swm_server *s) { (void)s; }
void swm_schedule_frame_done_only(struct swm_server *s) { (void)s; }
void swm_spawn_cmd(struct swm_server *s, const char *cmd) { (void)s; (void)cmd; }

void swm_vk_retire_texture(struct swm_vk *vk, struct swm_vk_texture *tex) {
    (void)vk; (void)tex;
}
bool swm_vk_defer_buffer_release(struct swm_vk *vk, struct wl_resource *buf_res) {
    (void)vk; (void)buf_res;
    g_defer_release_calls++;
    return false;
}
int swm_vk_get_dmabuf_modifiers(const struct swm_vk *vk, uint32_t fourcc,
                                uint64_t *out_mods, int max_mods) {
    (void)vk; (void)fourcc;
    if (out_mods && max_mods > 0) {
        out_mods[0] = 0ULL; /* DRM_FORMAT_MOD_LINEAR */
        return 1;
    }
    return 0;
}
bool swm_vk_upload_shm(struct swm_vk *vk, struct swm_surface *surf,
                       const void *pixels, uint32_t width, uint32_t height,
                       uint32_t stride, uint32_t shm_format,
                       int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h,
                       bool full_damage) {
    (void)vk; (void)surf; (void)pixels; (void)width; (void)height;
    (void)stride; (void)shm_format; (void)dmg_x; (void)dmg_y;
    (void)dmg_w; (void)dmg_h; (void)full_damage;
    return true;
}
bool swm_vk_import_dmabuf(struct swm_vk *vk, struct swm_surface *surf,
                          struct swm_dmabuf *dma) {
    (void)vk; (void)surf; (void)dma;
    return true;
}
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

/* ---------- Wire Harness ---------- */

struct wire_client {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_output *output;
    struct wl_seat *seat;
    struct xdg_wm_base *wm_base;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_viewporter *viewporter;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct zwp_input_method_manager_v2 *im_mgr;

    /* Observed events */
    int32_t xdg_out_x, xdg_out_y, xdg_out_w, xdg_out_h;
    char xdg_out_name[64];
    int xdg_out_events;
    int dmabuf_formats;
    int dmabuf_failed;
    int popup_configured;
    int toplevel_configured;
    int layer_configured;
    uint32_t im_grab_last_key;
    uint32_t im_grab_key_events;
    uint32_t im_grab_mod_events;
};

static void pump(struct swm_server *s, struct wire_client *c, int iters) {
    for (int i = 0; i < iters; i++) {
        wl_display_flush(c->dpy);
        wl_event_loop_dispatch(s->loop, 0);
        wl_display_flush_clients(s->display);
        wl_display_dispatch_pending(c->dpy);
        if (wl_display_prepare_read(c->dpy) == 0) {
            struct timeval tv = { 0, 1000 };
            fd_set rfds;
            FD_ZERO(&rfds);
            int fd = wl_display_get_fd(c->dpy);
            FD_SET(fd, &rfds);
            if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
                wl_display_read_events(c->dpy);
            } else {
                wl_display_cancel_read(c->dpy);
            }
        }
        wl_display_dispatch_pending(c->dpy);
    }
}

static void on_wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = on_wm_ping };

static void on_dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t fmt) {
    struct wire_client *c = data;
    (void)d; (void)fmt;
    c->dmabuf_formats++;
}
static void on_dmabuf_mod(void *data, struct zwp_linux_dmabuf_v1 *d,
                          uint32_t fmt, uint32_t hi, uint32_t lo) {
    struct wire_client *c = data;
    (void)d; (void)fmt; (void)hi; (void)lo;
    c->dmabuf_formats++;
}
static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    .format = on_dmabuf_format,
    .modifier = on_dmabuf_mod,
};

static void on_reg_global(void *data, struct wl_registry *reg,
                          uint32_t name, const char *iface, uint32_t version) {
    struct wire_client *c = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 7 ? version : 7);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 4 ? version : 4);
        xdg_wm_base_add_listener(c->wm_base, &wm_listener, c);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        c->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        c->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
        c->xdg_output_mgr = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, version < 3 ? version : 3);
    } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        c->dmabuf = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, version < 3 ? version : 3);
        zwp_linux_dmabuf_v1_add_listener(c->dmabuf, &dmabuf_listener, c);
    } else if (strcmp(iface, zwp_input_method_manager_v2_interface.name) == 0) {
        c->im_mgr = wl_registry_bind(reg, name, &zwp_input_method_manager_v2_interface, 1);
    }
}
static void on_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener reg_listener = {
    .global = on_reg_global,
    .global_remove = on_reg_remove,
};

static void on_xdg_out_pos(void *data, struct zxdg_output_v1 *o, int32_t x, int32_t y) {
    struct wire_client *c = data;
    (void)o;
    c->xdg_out_x = x;
    c->xdg_out_y = y;
    c->xdg_out_events++;
}
static void on_xdg_out_size(void *data, struct zxdg_output_v1 *o, int32_t w, int32_t h) {
    struct wire_client *c = data;
    (void)o;
    c->xdg_out_w = w;
    c->xdg_out_h = h;
    c->xdg_out_events++;
}
static void on_xdg_out_done(void *data, struct zxdg_output_v1 *o) {
    struct wire_client *c = data;
    (void)o;
    c->xdg_out_events++;
}
static void on_xdg_out_name(void *data, struct zxdg_output_v1 *o, const char *name) {
    struct wire_client *c = data;
    (void)o;
    snprintf(c->xdg_out_name, sizeof(c->xdg_out_name), "%s", name ? name : "");
    c->xdg_out_events++;
}
static void on_xdg_out_desc(void *data, struct zxdg_output_v1 *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}
static const struct zxdg_output_v1_listener xdg_out_listener = {
    .logical_position = on_xdg_out_pos,
    .logical_size = on_xdg_out_size,
    .done = on_xdg_out_done,
    .name = on_xdg_out_name,
    .description = on_xdg_out_desc,
};

static void on_xdg_surf_cfg(void *data, struct xdg_surface *xs, uint32_t serial) {
    struct wire_client *c = data;
    xdg_surface_ack_configure(xs, serial);
    c->toplevel_configured++;
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = on_xdg_surf_cfg };

static void on_popup_surf_cfg(void *data, struct xdg_surface *xs, uint32_t serial) {
    struct wire_client *c = data;
    xdg_surface_ack_configure(xs, serial);
    c->popup_configured++;
}
static const struct xdg_surface_listener popup_surf_listener = { .configure = on_popup_surf_cfg };

static void on_toplevel_cfg(void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)t; (void)w; (void)h; (void)states;
}
static void on_toplevel_close(void *data, struct xdg_toplevel *t) { (void)data; (void)t; }
static void on_toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {
    (void)data; (void)t; (void)w; (void)h;
}
static void on_toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps) {
    (void)data; (void)t; (void)caps;
}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = on_toplevel_cfg,
    .close = on_toplevel_close,
    .configure_bounds = on_toplevel_bounds,
    .wm_capabilities = on_toplevel_caps,
};

static void on_popup_cfg(void *data, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)data; (void)p; (void)x; (void)y; (void)w; (void)h;
}
static void on_popup_done(void *data, struct xdg_popup *p) { (void)data; (void)p; }
static void on_popup_repositioned(void *data, struct xdg_popup *p, uint32_t tok) {
    (void)data; (void)p; (void)tok;
}
static const struct xdg_popup_listener popup_listener = {
    .configure = on_popup_cfg,
    .popup_done = on_popup_done,
    .repositioned = on_popup_repositioned,
};

static void on_layer_cfg(void *data, struct zwlr_layer_surface_v1 *ls,
                         uint32_t serial, uint32_t w, uint32_t h) {
    struct wire_client *c = data;
    (void)w; (void)h;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    c->layer_configured++;
}
static void on_layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)data; (void)ls;
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = on_layer_cfg,
    .closed = on_layer_closed,
};

static void on_params_created(void *data, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *b) {
    (void)data; (void)p;
    if (b) wl_buffer_destroy(b);
}
static void on_params_failed(void *data, struct zwp_linux_buffer_params_v1 *p) {
    struct wire_client *c = data;
    (void)p;
    c->dmabuf_failed++;
}
static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    .created = on_params_created,
    .failed = on_params_failed,
};

static void on_im_grab_keymap(void *data, struct zwp_input_method_keyboard_grab_v2 *g,
                              uint32_t fmt, int32_t fd, uint32_t sz) {
    (void)data; (void)g; (void)fmt; (void)sz;
    if (fd >= 0) close(fd);
}
static void on_im_grab_key(void *data, struct zwp_input_method_keyboard_grab_v2 *g,
                           uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    struct wire_client *c = data;
    (void)g; (void)serial; (void)time; (void)state;
    c->im_grab_last_key = key;
    c->im_grab_key_events++;
}
static void on_im_grab_mods(void *data, struct zwp_input_method_keyboard_grab_v2 *g,
                            uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    struct wire_client *c = data;
    (void)g; (void)serial; (void)dep; (void)lat; (void)lock; (void)grp;
    c->im_grab_mod_events++;
}
static void on_im_grab_repeat(void *data, struct zwp_input_method_keyboard_grab_v2 *g,
                              int32_t rate, int32_t delay) {
    (void)data; (void)g; (void)rate; (void)delay;
}
static const struct zwp_input_method_keyboard_grab_v2_listener im_grab_listener = {
    .keymap = on_im_grab_keymap,
    .key = on_im_grab_key,
    .modifiers = on_im_grab_mods,
    .repeat_info = on_im_grab_repeat,
};

static struct wl_buffer *make_shm_buffer(struct wl_shm *shm, int w, int h, uint32_t fmt) {
    int stride = w * 4;
    size_t sz = (size_t)stride * (size_t)h;
    int fd = memfd_create("wls-wm-wire-shm", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)sz) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)sz);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, fmt);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void init_server(struct swm_server *s) {
    memset(s, 0, sizeof(*s));
    s->xkb_keymap_fd = -1;
    s->display = wl_display_create();
    assert(s->display != NULL);
    s->loop = wl_display_get_event_loop(s->display);
    swm_config_init_defaults(&s->config);
    swm_layout_init(&s->layout, 1280.0, 720.0, 1.0);
    assert(swm_wl_core_init(s));
    assert(swm_xdg_shell_init(s));
    assert(swm_layer_shell_init(s));
    assert(swm_protocols_ext_init(s));
    assert(swm_data_device_init(s));
    assert(swm_text_input_init(s));
    assert(swm_dmabuf_init(s));
}

static void finish_server(struct swm_server *s) {
    swm_wl_core_finish(s);
    swm_layout_finish(&s->layout);
    swm_config_free(&s->config);
    wl_display_destroy(s->display);
}

int main(void) {
    struct swm_server s;
    init_server(&s);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    struct wl_client *srv_client = wl_client_create(s.display, sv[0]);
    assert(srv_client != NULL);

    struct wire_client c;
    memset(&c, 0, sizeof(c));
    c.dpy = wl_display_connect_to_fd(sv[1]);
    assert(c.dpy != NULL);
    c.reg = wl_display_get_registry(c.dpy);
    wl_registry_add_listener(c.reg, &reg_listener, &c);

    pump(&s, &c, 8);
    assert(c.compositor && c.shm && c.output && c.seat && c.wm_base &&
           c.layer_shell && c.viewporter && c.xdg_output_mgr && c.dmabuf && c.im_mgr);

    /* 1. zxdg_output_manager_v1 reports logical size & updates on scale/mode change */
    struct zxdg_output_v1 *xout = zxdg_output_manager_v1_get_xdg_output(c.xdg_output_mgr, c.output);
    zxdg_output_v1_add_listener(xout, &xdg_out_listener, &c);
    pump(&s, &c, 6);
    assert(c.xdg_out_x == 0 && c.xdg_out_y == 0);
    assert(c.xdg_out_w == 1280 && c.xdg_out_h == 720);
    assert(c.xdg_out_name[0] != '\0');

    swm_layout_resize_viewport(&s.layout, 1920.0, 1080.0, 1.5);
    swm_output_broadcast_mode(&s);
    pump(&s, &c, 6);
    assert(c.xdg_out_w == 1920 && c.xdg_out_h == 1080);
    swm_layout_resize_viewport(&s.layout, 1280.0, 720.0, 1.0);
    swm_output_broadcast_mode(&s);
    pump(&s, &c, 4);

    /* 2. xdg_toplevel + double-buffered window_geometry + min/max_size + opaque_region + wp_viewport */
    struct wl_surface *tsurf = wl_compositor_create_surface(c.compositor);
    struct xdg_surface *txs = xdg_wm_base_get_xdg_surface(c.wm_base, tsurf);
    xdg_surface_add_listener(txs, &xdg_surf_listener, &c);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(txs);
    xdg_toplevel_add_listener(top, &toplevel_listener, &c);
    xdg_toplevel_set_min_size(top, 200, 150);
    xdg_toplevel_set_max_size(top, 900, 600);
    wl_surface_commit(tsurf);
    pump(&s, &c, 6);
    assert(c.toplevel_configured >= 1);

    /* Double-buffered set_window_geometry & wp_viewport must NOT apply before commit */
    struct wp_viewport *vp = wp_viewporter_get_viewport(c.viewporter, tsurf);
    wp_viewport_set_source(vp, wl_fixed_from_int(10), wl_fixed_from_int(20),
                           wl_fixed_from_int(200), wl_fixed_from_int(160));
    wp_viewport_set_destination(vp, 320, 240);
    xdg_surface_set_window_geometry(txs, 8, 12, 300, 220);
    pump(&s, &c, 4);

    struct swm_surface *srv_tsurf = NULL;
    struct swm_surface *it;
    wl_list_for_each(it, &s.surfaces, link) {
        if (it->view) { srv_tsurf = it; break; }
    }
    assert(srv_tsurf != NULL && srv_tsurf->view != NULL);
    assert(!srv_tsurf->has_vp_src && !srv_tsurf->has_vp_dst);
    assert(!srv_tsurf->view->has_geom);

    /* Attach ARGB8888 buffer + full opaque_region and commit */
    struct wl_buffer *tbuf = make_shm_buffer(c.shm, 320, 240, WL_SHM_FORMAT_ARGB8888);
    struct wl_region *oreg = wl_compositor_create_region(c.compositor);
    wl_region_add(oreg, 0, 0, 320, 240);
    wl_surface_set_opaque_region(tsurf, oreg);
    wl_surface_attach(tsurf, tbuf, 0, 0);
    wl_surface_commit(tsurf);
    pump(&s, &c, 6);

    assert(srv_tsurf->has_vp_src && fabs(srv_tsurf->vp_src_x - 10.0) < 0.01);
    assert(srv_tsurf->has_vp_dst && srv_tsurf->vp_dst_w == 320 && srv_tsurf->vp_dst_h == 240);
    assert(srv_tsurf->view->has_geom && srv_tsurf->view->geom_x == 8 && srv_tsurf->view->geom_w == 300);
    assert(srv_tsurf->view->min_w == 200 && srv_tsurf->view->max_w == 900);
    assert(srv_tsurf->is_opaque == true); /* opaque_region unlocked opaque pipeline on ARGB8888! */

    /* 3. zwlr_layer_shell_v1 + empty input_region click-through + get_popup anchoring */
    struct wl_surface *lsurf = wl_compositor_create_surface(c.compositor);
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        c.layer_shell, lsurf, c.output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "topbar");
    zwlr_layer_surface_v1_add_listener(ls, &layer_listener, &c);
    zwlr_layer_surface_v1_set_size(ls, 0, 28);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, 28);
    wl_surface_commit(lsurf);
    pump(&s, &c, 6);
    assert(c.layer_configured >= 1);

    /* Attach buffer + empty input_region -> click-through! */
    struct wl_buffer *lbuf = make_shm_buffer(c.shm, 1280, 28, WL_SHM_FORMAT_ARGB8888);
    struct wl_region *empty_in = wl_compositor_create_region(c.compositor);
    wl_surface_set_input_region(lsurf, empty_in);
    wl_surface_attach(lsurf, lbuf, 0, 0);
    wl_surface_commit(lsurf);
    pump(&s, &c, 6);
    assert(swm_layer_surface_at(&s, 100.0, 10.0, NULL, NULL) == NULL);

    /* Restore input region rect (0..200, 0..28) -> hits inside, passes through outside */
    wl_region_add(empty_in, 0, 0, 200, 28);
    wl_surface_set_input_region(lsurf, empty_in);
    wl_surface_commit(lsurf);
    pump(&s, &c, 6);
    assert(swm_layer_surface_at(&s, 100.0, 10.0, NULL, NULL) != NULL);
    assert(swm_layer_surface_at(&s, 500.0, 10.0, NULL, NULL) == NULL);

    /* Attach parentless xdg_popup to layer surface via zwlr_layer_surface_v1.get_popup */
    struct wl_surface *psurf = wl_compositor_create_surface(c.compositor);
    struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c.wm_base, psurf);
    xdg_surface_add_listener(pxs, &popup_surf_listener, &c);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.wm_base);
    xdg_positioner_set_size(pos, 180, 120);
    xdg_positioner_set_anchor_rect(pos, 20, 28, 40, 1);
    struct xdg_popup *pop = xdg_surface_get_popup(pxs, NULL, pos);
    xdg_popup_add_listener(pop, &popup_listener, &c);
    zwlr_layer_surface_v1_get_popup(ls, pop);
    wl_surface_commit(psurf);
    pump(&s, &c, 6);
    assert(c.popup_configured >= 1);
    assert(!wl_list_empty(&s.popups));
    struct swm_popup *srv_pop = wl_container_of(s.popups.next, srv_pop, link);
    assert(srv_pop->parent_layer != NULL);
    assert(srv_pop->configured == true);

    /* 4. zwp_linux_dmabuf_v1 format advertisements + invalid params rejection */
    assert(c.dmabuf_formats > 0);
    struct zwp_linux_buffer_params_v1 *dp = zwp_linux_dmabuf_v1_create_params(c.dmabuf);
    zwp_linux_buffer_params_v1_add_listener(dp, &params_listener, &c);
    zwp_linux_buffer_params_v1_create(dp, 0, 0, 0x34325241u, 0);
    pump(&s, &c, 6);
    assert(c.dmabuf_failed == 1);

    /* 5. zwp_input_method_v2 keyboard grab forwarding + input_popup_surface role */
    struct zwp_input_method_v2 *im = zwp_input_method_manager_v2_get_input_method(c.im_mgr, c.seat);
    struct zwp_input_method_keyboard_grab_v2 *grab = zwp_input_method_v2_grab_keyboard(im);
    zwp_input_method_keyboard_grab_v2_add_listener(grab, &im_grab_listener, &c);
    struct wl_surface *im_surf = wl_compositor_create_surface(c.compositor);
    struct zwp_input_popup_surface_v2 *im_pop = zwp_input_method_v2_get_input_popup_surface(im, im_surf);
    pump(&s, &c, 6);

    assert(swm_text_input_has_active_im(&s));
    assert(!wl_list_empty(&s.im_popups));
    struct swm_im_popup *srv_ip = wl_container_of(s.im_popups.next, srv_ip, link);
    assert(srv_ip->surface != NULL && swm_surface_has_role(srv_ip->surface));

    /* Forward key & modifier through swm_seat_send_key/modifiers -> IM grab receives them */
    swm_seat_send_key(&s, 100, 30, WL_KEYBOARD_KEY_STATE_PRESSED);
    swm_seat_send_modifiers(&s);
    pump(&s, &c, 6);
    assert(c.im_grab_key_events == 1 && c.im_grab_last_key == 30);
    assert(c.im_grab_mod_events == 1);

    /* 6. Shared actions & edge detection sanity */
    assert(swm_parse_action_name("toggle-overview") == SWM_ACT_TOGGLE_OVERVIEW);
    assert(swm_parse_action_name("spawn") == SWM_ACT_NONE);
    assert(swm_detect_edge_zone(&s.layout, 2.0, 2.0) == SWM_EDGE_TOP_LEFT);

    /* Clean teardown (must pass ASan + UBSan + LSan with 0 leaks) */
    zwp_input_popup_surface_v2_destroy(im_pop);
    wl_surface_destroy(im_surf);
    zwp_input_method_keyboard_grab_v2_release(grab);
    zwp_input_method_v2_destroy(im);
    zwp_linux_buffer_params_v1_destroy(dp);
    xdg_popup_destroy(pop);
    xdg_positioner_destroy(pos);
    xdg_surface_destroy(pxs);
    wl_surface_destroy(psurf);
    zwlr_layer_surface_v1_destroy(ls);
    wl_surface_destroy(lsurf);
    wl_buffer_destroy(lbuf);
    wl_region_destroy(empty_in);
    wp_viewport_destroy(vp);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(txs);
    wl_surface_destroy(tsurf);
    wl_buffer_destroy(tbuf);
    wl_region_destroy(oreg);
    zxdg_output_v1_destroy(xout);
    zwp_input_method_manager_v2_destroy(c.im_mgr);
    zwp_linux_dmabuf_v1_destroy(c.dmabuf);
    zxdg_output_manager_v1_destroy(c.xdg_output_mgr);
    wp_viewporter_destroy(c.viewporter);
    zwlr_layer_shell_v1_destroy(c.layer_shell);
    xdg_wm_base_destroy(c.wm_base);
    wl_seat_destroy(c.seat);
    wl_output_destroy(c.output);
    wl_shm_destroy(c.shm);
    wl_compositor_destroy(c.compositor);
    wl_registry_destroy(c.reg);
    pump(&s, &c, 6);
    wl_display_disconnect(c.dpy);
    wl_event_loop_dispatch(s.loop, 0);

    finish_server(&s);
    printf("All real-wire Wayland protocol tests passed (wl_core, xdg_shell, layer_shell, dmabuf, viewporter, xdg_output, input_method_v2, actions)!\n");
    return 0;
}
