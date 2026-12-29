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
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include <libdrm/drm_fourcc.h>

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
bool swm_vk_defer_buffer_release_ex(struct swm_vk *vk, struct wl_resource *buf_res,
                                    struct swm_syncobj_release *syncobj_rel) {
    (void)vk; (void)buf_res; (void)syncobj_rel;
    g_defer_release_calls++;
    return false;
}
void swm_vk_poll_releases(struct swm_vk *vk) { (void)vk; }
void swm_vk_wait_last_drm_frame(struct swm_vk *vk) { (void)vk; }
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
    struct wl_output *outputs[4];
    int output_count;
    struct wl_seat *seat;
    struct xdg_wm_base *wm_base;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_viewporter *viewporter;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct zwp_input_method_manager_v2 *im_mgr;
    struct wp_linux_drm_syncobj_manager_v1 *syncobj_mgr;
    struct zwlr_output_manager_v1 *output_mgr;

    /* Observed events */
    int32_t xdg_out_x, xdg_out_y, xdg_out_w, xdg_out_h;
    char xdg_out_name[64];
    int xdg_out_events;
    int dmabuf_formats;
    int dmabuf_created;
    struct wl_buffer *last_dmabuf;
    int dmabuf_failed;
    int popup_configured;
    int toplevel_configured;
    int layer_configured;
    uint32_t im_grab_last_key;
    uint32_t im_grab_key_events;
    uint32_t im_grab_mod_events;
    uint32_t im_grab_keymap_events;
    uint32_t im_grab_repeat_events;

    /* Pointer/keyboard leave counters for session-lock testing */
    int ptr_leave_events;
    int kb_leave_events;

    /* wlr-output-management-v1 observed state */
    struct zwlr_output_head_v1 *om_heads[8];
    int om_head_count;
    struct zwlr_output_mode_v1 *om_modes[16];
    int om_mode_count;
    uint32_t om_serial;
    int om_done_events;
    int om_cfg_succeeded;
    int om_cfg_failed;
    int om_cfg_cancelled;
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

static const struct zwlr_output_manager_v1_listener om_mgr_listener;

static void on_reg_global(void *data, struct wl_registry *reg,
                          uint32_t name, const char *iface, uint32_t version) {
    struct wire_client *c = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        struct wl_output *o = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
        if (c->output_count < 4) c->outputs[c->output_count++] = o;
        if (!c->output) c->output = o;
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
    } else if (strcmp(iface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0) {
        c->syncobj_mgr = wl_registry_bind(reg, name, &wp_linux_drm_syncobj_manager_v1_interface, 1);
    } else if (strcmp(iface, zwlr_output_manager_v1_interface.name) == 0) {
        c->output_mgr = wl_registry_bind(reg, name, &zwlr_output_manager_v1_interface, version < 4 ? version : 4);
        zwlr_output_manager_v1_add_listener(c->output_mgr, &om_mgr_listener, c);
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
    struct wire_client *c = data;
    (void)p;
    c->dmabuf_created++;
    if (c->last_dmabuf) wl_buffer_destroy(c->last_dmabuf);
    c->last_dmabuf = b;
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

/* ---------- wlr-output-management-v1 client listeners ---------- */

static void on_om_mode_size(void *d, struct zwlr_output_mode_v1 *m, int32_t w, int32_t h) {
    (void)d; (void)m; (void)w; (void)h;
}
static void on_om_mode_refresh(void *d, struct zwlr_output_mode_v1 *m, int32_t r) {
    (void)d; (void)m; (void)r;
}
static void on_om_mode_preferred(void *d, struct zwlr_output_mode_v1 *m) { (void)d; (void)m; }
static void on_om_mode_finished(void *d, struct zwlr_output_mode_v1 *m) { (void)d; (void)m; }
static const struct zwlr_output_mode_v1_listener om_mode_listener = {
    .size = on_om_mode_size,
    .refresh = on_om_mode_refresh,
    .preferred = on_om_mode_preferred,
    .finished = on_om_mode_finished,
};

static void on_om_head_name(void *d, struct zwlr_output_head_v1 *h, const char *n) { (void)d; (void)h; (void)n; }
static void on_om_head_desc(void *d, struct zwlr_output_head_v1 *h, const char *n) { (void)d; (void)h; (void)n; }
static void on_om_head_phys(void *d, struct zwlr_output_head_v1 *h, int32_t w, int32_t hh) { (void)d; (void)h; (void)w; (void)hh; }
static void on_om_head_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) {
    struct wire_client *c = d;
    (void)h;
    zwlr_output_mode_v1_add_listener(m, &om_mode_listener, c);
    if (c->om_mode_count < 16) c->om_modes[c->om_mode_count++] = m;
}
static void on_om_head_enabled(void *d, struct zwlr_output_head_v1 *h, int32_t e) { (void)d; (void)h; (void)e; }
static void on_om_head_cur_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)d; (void)h; (void)m; }
static void on_om_head_pos(void *d, struct zwlr_output_head_v1 *h, int32_t x, int32_t y) { (void)d; (void)h; (void)x; (void)y; }
static void on_om_head_transform(void *d, struct zwlr_output_head_v1 *h, int32_t t) { (void)d; (void)h; (void)t; }
static void on_om_head_scale(void *d, struct zwlr_output_head_v1 *h, wl_fixed_t s) { (void)d; (void)h; (void)s; }
static void on_om_head_finished(void *d, struct zwlr_output_head_v1 *h) { (void)d; (void)h; }
static void on_om_head_make(void *d, struct zwlr_output_head_v1 *h, const char *m) { (void)d; (void)h; (void)m; }
static void on_om_head_model(void *d, struct zwlr_output_head_v1 *h, const char *m) { (void)d; (void)h; (void)m; }
static void on_om_head_serial(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void on_om_head_vrr(void *d, struct zwlr_output_head_v1 *h, uint32_t st) { (void)d; (void)h; (void)st; }
static const struct zwlr_output_head_v1_listener om_head_listener = {
    .name = on_om_head_name,
    .description = on_om_head_desc,
    .physical_size = on_om_head_phys,
    .mode = on_om_head_mode,
    .enabled = on_om_head_enabled,
    .current_mode = on_om_head_cur_mode,
    .position = on_om_head_pos,
    .transform = on_om_head_transform,
    .scale = on_om_head_scale,
    .finished = on_om_head_finished,
    .make = on_om_head_make,
    .model = on_om_head_model,
    .serial_number = on_om_head_serial,
    .adaptive_sync = on_om_head_vrr,
};

static void on_om_head(void *data, struct zwlr_output_manager_v1 *mgr, struct zwlr_output_head_v1 *h) {
    struct wire_client *c = data;
    (void)mgr;
    zwlr_output_head_v1_add_listener(h, &om_head_listener, c);
    if (c->om_head_count < 8) c->om_heads[c->om_head_count++] = h;
}
static void on_om_done(void *data, struct zwlr_output_manager_v1 *mgr, uint32_t serial) {
    struct wire_client *c = data;
    (void)mgr;
    c->om_serial = serial;
    c->om_done_events++;
}
static void on_om_finished(void *data, struct zwlr_output_manager_v1 *mgr) { (void)data; (void)mgr; }
static const struct zwlr_output_manager_v1_listener om_mgr_listener = {
    .head = on_om_head,
    .done = on_om_done,
    .finished = on_om_finished,
};

static void on_om_cfg_ok(void *data, struct zwlr_output_configuration_v1 *cfg) {
    struct wire_client *c = data; (void)cfg; c->om_cfg_succeeded++;
}
static void on_om_cfg_fail(void *data, struct zwlr_output_configuration_v1 *cfg) {
    struct wire_client *c = data; (void)cfg; c->om_cfg_failed++;
}
static void on_om_cfg_cancel(void *data, struct zwlr_output_configuration_v1 *cfg) {
    struct wire_client *c = data; (void)cfg; c->om_cfg_cancelled++;
}
static const struct zwlr_output_configuration_v1_listener om_cfg_listener = {
    .succeeded = on_om_cfg_ok,
    .failed = on_om_cfg_fail,
    .cancelled = on_om_cfg_cancel,
};

static void on_im_grab_keymap(void *data, struct zwp_input_method_keyboard_grab_v2 *g,
                              uint32_t fmt, int32_t fd, uint32_t sz) {
    struct wire_client *c = data;
    (void)g; (void)fmt; (void)sz;
    if (fd >= 0) close(fd);
    c->im_grab_keymap_events++;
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
    struct wire_client *c = data;
    (void)g; (void)rate; (void)delay;
    c->im_grab_repeat_events++;
}
static const struct zwp_input_method_keyboard_grab_v2_listener im_grab_listener = {
    .keymap = on_im_grab_keymap,
    .key = on_im_grab_key,
    .modifiers = on_im_grab_mods,
    .repeat_info = on_im_grab_repeat,
};

static void on_ptr_enter(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)ser; (void)s; (void)x; (void)y;
}
static void on_ptr_leave(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s) {
    struct wire_client *c = d; (void)p; (void)ser; (void)s;
    c->ptr_leave_events++;
}
static void on_ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t; (void)x; (void)y;
}
static void on_ptr_button(void *d, struct wl_pointer *p, uint32_t ser, uint32_t t, uint32_t b, uint32_t st) {
    (void)d; (void)p; (void)ser; (void)t; (void)b; (void)st;
}
static void on_ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
    (void)d; (void)p; (void)t; (void)a; (void)v;
}
static void on_ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void on_ptr_axis_src(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void on_ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void on_ptr_axis_disc(void *d, struct wl_pointer *p, uint32_t a, int32_t dsc) { (void)d; (void)p; (void)a; (void)dsc; }
static const struct wl_pointer_listener ptr_listener = {
    .enter = on_ptr_enter, .leave = on_ptr_leave, .motion = on_ptr_motion,
    .button = on_ptr_button, .axis = on_ptr_axis, .frame = on_ptr_frame,
    .axis_source = on_ptr_axis_src, .axis_stop = on_ptr_axis_stop, .axis_discrete = on_ptr_axis_disc,
};

static void on_kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t sz) {
    (void)d; (void)k; (void)f; (void)sz; if (fd >= 0) close(fd);
}
static void on_kb_enter(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)k; (void)ser; (void)s; (void)keys;
}
static void on_kb_leave(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *s) {
    struct wire_client *c = d; (void)k; (void)ser; (void)s;
    c->kb_leave_events++;
}
static void on_kb_key(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t t, uint32_t key, uint32_t st) {
    (void)d; (void)k; (void)ser; (void)t; (void)key; (void)st;
}
static void on_kb_mods(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    (void)d; (void)k; (void)ser; (void)dep; (void)lat; (void)lock; (void)grp;
}
static void on_kb_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t del) {
    (void)d; (void)k; (void)r; (void)del;
}
static const struct wl_keyboard_listener kb_listener = {
    .keymap = on_kb_keymap, .enter = on_kb_enter, .leave = on_kb_leave,
    .key = on_kb_key, .modifiers = on_kb_mods, .repeat_info = on_kb_repeat,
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
    assert(swm_syncobj_init_mock(s));
    assert(swm_output_mgmt_init(s));
}

static void finish_server(struct swm_server *s) {
    wl_display_destroy_clients(s->display);
    swm_dmabuf_finish(s);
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
           c.layer_shell && c.viewporter && c.xdg_output_mgr && c.dmabuf &&
           c.im_mgr && c.syncobj_mgr && c.output_mgr);
    assert(c.om_done_events >= 1 && c.om_head_count == 1 && c.om_mode_count >= 1);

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

    /* Wave 1: Reloading XKB broadcasts updated keymap + repeat_info to active IM keyboard grab */
    uint32_t prev_km = c.im_grab_keymap_events;
    uint32_t prev_rep = c.im_grab_repeat_events;
    assert(swm_seat_reload_xkb(&s));
    pump(&s, &c, 6);
    assert(c.im_grab_keymap_events == prev_km + 1);
    assert(c.im_grab_repeat_events == prev_rep + 1);

    /* Wave 1: Inert wl_touch resource (get_touch + release must not disconnect client) */
    struct wl_touch *touch = wl_seat_get_touch(c.seat);
    assert(touch != NULL);
    pump(&s, &c, 4);
    wl_touch_release(touch);
    pump(&s, &c, 4);
    assert(wl_display_get_error(c.dpy) == 0);

    /* Wave 1: Session lock clears pointer focus & guards against duplicate wl_keyboard.leave */
    struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
    wl_pointer_add_listener(ptr, &ptr_listener, &c);
    struct wl_keyboard *kb = wl_seat_get_keyboard(c.seat);
    wl_keyboard_add_listener(kb, &kb_listener, &c);
    pump(&s, &c, 6);
    swm_seat_set_keyboard_focus(&s, srv_tsurf->view);
    swm_seat_pointer_motion(&s, 200, srv_tsurf->view->x + 10.0, srv_tsurf->view->y + 10.0);
    pump(&s, &c, 6);
    int ptr_leaves_before = c.ptr_leave_events;
    int kb_leaves_before = c.kb_leave_events;
    s.session_lock_active = true;
    swm_seat_sync_lock_focus(&s, true);
    swm_seat_sync_lock_focus(&s, true); /* second call must NOT send duplicate wl_keyboard.leave */
    pump(&s, &c, 6);
    assert(c.ptr_leave_events == ptr_leaves_before + 1);
    assert(c.kb_leave_events == kb_leaves_before + 1);
    s.session_lock_active = false;
    swm_seat_sync_lock_focus(&s, false);
    pump(&s, &c, 4);
    wl_keyboard_release(kb);
    wl_pointer_release(ptr);
    pump(&s, &c, 4);

    /* 6. Tier 3: Multi-plane DMA-BUF (reject unrenderable NV12, accept 2-plane compressed RGB) & syncobj */
    int dma_fd0 = memfd_create("wls-wm-dma0", MFD_CLOEXEC);
    int dma_fd1 = memfd_create("wls-wm-dma1", MFD_CLOEXEC);
    assert(dma_fd0 >= 0 && dma_fd1 >= 0);

    /* Unrenderable 2-plane NV12 DMA-BUF is rejected cleanly via failed event */
    struct zwp_linux_buffer_params_v1 *dp_nv12 = zwp_linux_dmabuf_v1_create_params(c.dmabuf);
    zwp_linux_buffer_params_v1_add_listener(dp_nv12, &params_listener, &c);
    zwp_linux_buffer_params_v1_add(dp_nv12, dma_fd0, 0, 0, 64, 0, 0);
    zwp_linux_buffer_params_v1_add(dp_nv12, dma_fd1, 1, 0, 64, 0, 0);
    zwp_linux_buffer_params_v1_create(dp_nv12, 64, 64, DRM_FORMAT_NV12, 0);
    pump(&s, &c, 6);
    assert(c.dmabuf_failed == 2 && c.dmabuf_created == 0);

    /* 2-plane compressed RGB DMA-BUF + explicit syncobj commit */
    struct zwp_linux_buffer_params_v1 *dp_ccs = zwp_linux_dmabuf_v1_create_params(c.dmabuf);
    zwp_linux_buffer_params_v1_add_listener(dp_ccs, &params_listener, &c);
    zwp_linux_buffer_params_v1_add(dp_ccs, dma_fd0, 0, 0, 256, 0, 0);
    zwp_linux_buffer_params_v1_add(dp_ccs, dma_fd1, 1, 0, 64, 0, 0);
    zwp_linux_buffer_params_v1_create(dp_ccs, 64, 64, DRM_FORMAT_XRGB8888, 0);
    pump(&s, &c, 6);
    assert(c.dmabuf_created == 1 && c.last_dmabuf != NULL);

    struct wl_surface *sync_surf = wl_compositor_create_surface(c.compositor);
    struct wp_linux_drm_syncobj_surface_v1 *sync_s =
        wp_linux_drm_syncobj_manager_v1_get_surface(c.syncobj_mgr, sync_surf);
    int tl_fd = memfd_create("wls-wm-tl", MFD_CLOEXEC);
    assert(tl_fd >= 0);
    struct wp_linux_drm_syncobj_timeline_v1 *tl =
        wp_linux_drm_syncobj_manager_v1_import_timeline(c.syncobj_mgr, tl_fd);
    close(tl_fd);
    close(dma_fd0);
    close(dma_fd1);

    wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync_s, tl, 0, 1);
    wp_linux_drm_syncobj_surface_v1_set_release_point(sync_s, tl, 0, 2);
    wl_surface_attach(sync_surf, c.last_dmabuf, 0, 0);
    wl_surface_commit(sync_surf);
    pump(&s, &c, 6);

    /* 7. Tier 3: wlr-output-management-unstable-v1 test, apply & stale-serial cancel */
    uint32_t valid_serial = c.om_serial;
    struct zwlr_output_configuration_v1 *oc_test =
        zwlr_output_manager_v1_create_configuration(c.output_mgr, valid_serial);
    zwlr_output_configuration_v1_add_listener(oc_test, &om_cfg_listener, &c);
    struct zwlr_output_configuration_head_v1 *och_test =
        zwlr_output_configuration_v1_enable_head(oc_test, c.om_heads[0]);
    zwlr_output_configuration_head_v1_set_scale(och_test, wl_fixed_from_double(1.5));
    zwlr_output_configuration_head_v1_set_position(och_test, 100, 0);
    zwlr_output_configuration_v1_test(oc_test);
    pump(&s, &c, 6);
    assert(c.om_cfg_succeeded == 1);
    assert(fabs(s.layout.scale - 1.0) < 0.01); /* test() must not mutate */

    struct zwlr_output_configuration_v1 *oc_apply =
        zwlr_output_manager_v1_create_configuration(c.output_mgr, valid_serial);
    zwlr_output_configuration_v1_add_listener(oc_apply, &om_cfg_listener, &c);
    struct zwlr_output_configuration_head_v1 *och_apply =
        zwlr_output_configuration_v1_enable_head(oc_apply, c.om_heads[0]);
    zwlr_output_configuration_head_v1_set_scale(och_apply, wl_fixed_from_double(1.5));
    zwlr_output_configuration_head_v1_set_position(och_apply, 100, 0);
    zwlr_output_configuration_v1_apply(oc_apply);
    pump(&s, &c, 6);
    assert(c.om_cfg_succeeded == 2);
    assert(fabs(s.layout.scale - 1.5) < 0.01);
    assert(c.xdg_out_x == 100 && c.xdg_out_y == 0);
    assert(c.om_serial != valid_serial);

    /* Stale serial is cleanly cancelled */
    struct zwlr_output_configuration_v1 *oc_stale =
        zwlr_output_manager_v1_create_configuration(c.output_mgr, valid_serial);
    zwlr_output_configuration_v1_add_listener(oc_stale, &om_cfg_listener, &c);
    zwlr_output_configuration_v1_apply(oc_stale);
    pump(&s, &c, 6);
    assert(c.om_cfg_cancelled == 1);

    /* Output management is blocked with failed while session is locked */
    s.session_lock_active = true;
    struct zwlr_output_configuration_v1 *oc_locked =
        zwlr_output_manager_v1_create_configuration(c.output_mgr, c.om_serial);
    zwlr_output_configuration_v1_add_listener(oc_locked, &om_cfg_listener, &c);
    struct zwlr_output_configuration_head_v1 *och_locked =
        zwlr_output_configuration_v1_enable_head(oc_locked, c.om_heads[c.om_head_count - 1]);
    zwlr_output_configuration_head_v1_set_scale(och_locked, wl_fixed_from_double(2.0));
    zwlr_output_configuration_v1_apply(oc_locked);
    pump(&s, &c, 6);
    assert(c.om_cfg_failed == 1);
    assert(fabs(s.layout.scale - 1.5) < 0.01);
    s.session_lock_active = false;
    zwlr_output_configuration_head_v1_destroy(och_locked);
    zwlr_output_configuration_v1_destroy(oc_locked);

    /* 8. Wave 2+3: multi-CRTC output_mgmt (2 enabled heads), mode switching,
     * per-head wl_output globals & per-output layer_shell isolation */
    s.output_head_count = 2;
    s.output_heads[0].mode_count = 2;
    s.output_heads[0].modes[1] = (struct swm_output_head_mode){ 1920, 1080, 120000, false };
    snprintf(s.output_heads[1].name, sizeof(s.output_heads[1].name), "DP-1");
    snprintf(s.output_heads[1].description, sizeof(s.output_heads[1].description), "Mock DP-1");
    snprintf(s.output_heads[1].make, sizeof(s.output_heads[1].make), "Test");
    snprintf(s.output_heads[1].model, sizeof(s.output_heads[1].model), "DP-1");
    s.output_heads[1].enabled = true;
    s.output_heads[1].active_workspace = 1;
    s.output_heads[1].scale = 1.0;
    s.output_heads[1].x = 1280;
    s.output_heads[1].y = 0;
    s.output_heads[1].mode_count = 1;
    s.output_heads[1].current_mode_idx = 0;
    s.output_heads[1].modes[0] = (struct swm_output_head_mode){ 1920, 1080, 60000, true };
    swm_outputs_sync_globals(&s);
    swm_output_mgmt_notify_all(&s);
    pump(&s, &c, 8);
    assert(c.output_count == 2 && c.outputs[1] != NULL);

    /* Secondary wl_output gets its own xdg-output geometry & independent layer_shell width */
    struct zxdg_output_v1 *xout2 = zxdg_output_manager_v1_get_xdg_output(c.xdg_output_mgr, c.outputs[1]);
    zxdg_output_v1_add_listener(xout2, &xdg_out_listener, &c);
    pump(&s, &c, 6);
    assert(strcmp(c.xdg_out_name, "DP-1") == 0);
    assert(c.xdg_out_x == 1280 && c.xdg_out_y == 0);
    assert(c.xdg_out_w == 1920 && c.xdg_out_h == 1080);

    struct wl_surface *lsurf2 = wl_compositor_create_surface(c.compositor);
    struct zwlr_layer_surface_v1 *ls2 = zwlr_layer_shell_v1_get_layer_surface(
        c.layer_shell, lsurf2, c.outputs[1], ZWLR_LAYER_SHELL_V1_LAYER_TOP, "topbar-dp1");
    zwlr_layer_surface_v1_add_listener(ls2, &layer_listener, &c);
    zwlr_layer_surface_v1_set_size(ls2, 0, 28);
    zwlr_layer_surface_v1_set_anchor(ls2,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls2, 28);
    wl_surface_commit(lsurf2);
    pump(&s, &c, 6);
    struct swm_layer_surface *srv_ls2 = NULL, *ls_it;
    wl_list_for_each(ls_it, &s.layer_surfaces, link) {
        if (strcmp(ls_it->output_name, "DP-1") == 0) { srv_ls2 = ls_it; break; }
    }
    assert(srv_ls2 != NULL && srv_ls2->w == 1920 && srv_ls2->h == 28);

    /* Mode switching via wlr-output-management-v1 on head 0 (select mode index 1) */
    int mode_idx_start = c.om_mode_count - 3; /* 2 modes for head 0 + 1 mode for head 1 */
    assert(mode_idx_start >= 0 && mode_idx_start + 1 < c.om_mode_count);
    struct zwlr_output_configuration_v1 *oc_mode =
        zwlr_output_manager_v1_create_configuration(c.output_mgr, c.om_serial);
    zwlr_output_configuration_v1_add_listener(oc_mode, &om_cfg_listener, &c);
    struct zwlr_output_configuration_head_v1 *och_mode =
        zwlr_output_configuration_v1_enable_head(oc_mode, c.om_heads[c.om_head_count - 2]);
    zwlr_output_configuration_head_v1_set_mode(och_mode, c.om_modes[mode_idx_start + 1]);
    struct zwlr_output_configuration_head_v1 *och_mode2 =
        zwlr_output_configuration_v1_enable_head(oc_mode, c.om_heads[c.om_head_count - 1]);
    zwlr_output_configuration_v1_apply(oc_mode);
    pump(&s, &c, 6);
    assert(c.om_cfg_succeeded == 3);
    assert(s.output_heads[0].current_mode_idx == 1);
    zwlr_output_configuration_head_v1_destroy(och_mode2);
    zwlr_output_configuration_head_v1_destroy(och_mode);
    zwlr_output_configuration_v1_destroy(oc_mode);

    zwlr_layer_surface_v1_destroy(ls2);
    wl_surface_destroy(lsurf2);
    zxdg_output_v1_destroy(xout2);
    pump(&s, &c, 4);

    s.active_output_idx = 0;
    s.output_heads[0].focused = true;
    s.output_heads[0].active_workspace = 0;
    swm_execute_action(&s, SWM_ACT_FOCUS_OUTPUT, "next");
    assert(s.active_output_idx == 1);
    assert(s.output_heads[1].focused && !s.output_heads[0].focused);
    assert(s.layout.active_ws && s.layout.active_ws->index == 1);
    swm_execute_action(&s, SWM_ACT_FOCUS_OUTPUT, "prev");
    assert(s.active_output_idx == 0);
    assert(s.layout.active_ws && s.layout.active_ws->index == 0);

    /* 9. Shared actions & edge detection sanity */
    assert(swm_parse_action_name("toggle-overview") == SWM_ACT_TOGGLE_OVERVIEW);
    assert(swm_parse_action_name("scratchpad-next") == SWM_ACT_SCRATCHPAD_NEXT);
    assert(swm_parse_action_name("spawn") == SWM_ACT_NONE);
    assert(swm_detect_edge_zone(&s.layout, 2.0, 2.0) == SWM_EDGE_TOP_LEFT);

    /* Clean teardown (must pass ASan + UBSan + LSan with 0 leaks) */
    zwlr_output_configuration_v1_destroy(oc_stale);
    zwlr_output_configuration_head_v1_destroy(och_apply);
    zwlr_output_configuration_v1_destroy(oc_apply);
    zwlr_output_configuration_head_v1_destroy(och_test);
    zwlr_output_configuration_v1_destroy(oc_test);
    for (int i = 0; i < c.om_mode_count; i++) zwlr_output_mode_v1_release(c.om_modes[i]);
    for (int i = 0; i < c.om_head_count; i++) zwlr_output_head_v1_release(c.om_heads[i]);
    zwlr_output_manager_v1_stop(c.output_mgr);
    zwlr_output_manager_v1_destroy(c.output_mgr);
    wp_linux_drm_syncobj_surface_v1_destroy(sync_s);
    wp_linux_drm_syncobj_timeline_v1_destroy(tl);
    wl_surface_destroy(sync_surf);
    if (c.last_dmabuf) wl_buffer_destroy(c.last_dmabuf);
    zwp_linux_buffer_params_v1_destroy(dp_ccs);
    zwp_linux_buffer_params_v1_destroy(dp_nv12);
    wp_linux_drm_syncobj_manager_v1_destroy(c.syncobj_mgr);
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
    for (int i = 0; i < c.output_count; i++) {
        if (c.outputs[i]) wl_output_destroy(c.outputs[i]);
    }
    wl_shm_destroy(c.shm);
    wl_compositor_destroy(c.compositor);
    wl_registry_destroy(c.reg);
    pump(&s, &c, 6);
    wl_display_disconnect(c.dpy);
    wl_event_loop_dispatch(s.loop, 0);

    finish_server(&s);
    printf("All real-wire Wayland protocol tests passed (wl_core, xdg_shell, layer_shell, multi-plane dmabuf, syncobj_v1, output_mgmt_v1, viewporter, xdg_output, input_method_v2, actions)!\n");
    return 0;
}
