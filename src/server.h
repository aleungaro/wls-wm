#ifndef SCROLLWM_SERVER_H
#define SCROLLWM_SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

/* Forward declarations */
struct swm_server;
struct swm_config;
struct swm_surface;
struct swm_view;
struct swm_column;
struct swm_workspace;
struct swm_vk;
struct swm_vk_texture;
struct swm_backend;

/* ---------- Timing ---------- */

static inline uint64_t swm_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint32_t swm_now_ms(void) {
    return (uint32_t)(swm_now_ns() / 1000000ULL);
}

/* ---------- Analytical Spring Physics ---------- */

struct swm_spring {
    double pos;
    double vel;
    double target;
    double stiffness;
    double damping_ratio;
    double epsilon;
    bool active;
};

void swm_spring_init(struct swm_spring *s, double initial_pos,
                     double stiffness, double damping_ratio, double epsilon);
void swm_spring_set_target(struct swm_spring *s, double target);
void swm_spring_impulse(struct swm_spring *s, double delta_pos, double vel);
void swm_spring_snap(struct swm_spring *s, double pos);
bool swm_spring_step(struct swm_spring *s, double dt_sec);

/* ---------- DMA-BUF Buffer ---------- */

#define SWM_MAX_DMABUF_PLANES 4
#define SWM_MAX_BUFFER_DIM    8192

struct swm_dmabuf {
    struct swm_server *server;
    struct wl_resource *resource;
    uint32_t width;
    uint32_t height;
    uint32_t format;    /* DRM_FORMAT_* fourcc */
    uint64_t modifier;  /* DRM_FORMAT_MOD_* */
    uint32_t flags;
    int n_planes;
    int fds[SWM_MAX_DMABUF_PLANES];
    uint32_t offsets[SWM_MAX_DMABUF_PLANES];
    uint32_t strides[SWM_MAX_DMABUF_PLANES];

    /* Cached Vulkan texture owned by this wl_buffer (zero re-import per commit) */
    struct swm_vk_texture *vk_tex;
};

/* ---------- Wayland Surface ---------- */

struct swm_frame_cb {
    struct wl_resource *resource;
    struct wl_list link;
};

struct swm_surface {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list link;

    /* Pending state (applied on wl_surface.commit) */
    struct wl_resource *pending_buffer;
    struct wl_listener pending_buf_destroy;
    bool has_pending_buffer;
    bool pending_damaged;
    struct wl_list pending_frame_cbs;

    /* Committed current state */
    struct wl_resource *current_buffer;
    struct wl_listener current_buf_destroy;
    int32_t width;
    int32_t height;
    int32_t buffer_scale;
    bool is_opaque;
    bool buffer_dirty;
    uint64_t last_frame_done_ns;
    struct wl_list frame_cbs;

    /* Renderer texture cache (owned by surface if vk_tex_owned, else borrowed from swm_dmabuf) */
    struct swm_vk_texture *vk_tex;
    bool vk_tex_owned;

    /* Optional role back-pointer */
    struct swm_view *view;
};

/* ---------- Scrollable Tiling Layout (2D Canvas: Workspaces x Columns) ---------- */

enum swm_center_mode {
    SWM_CENTER_NEVER = 0,
    SWM_CENTER_ON_OVERFLOW = 1,
    SWM_CENTER_ALWAYS = 2,
};

#define SWM_MAX_WIDTH_PRESETS 8

struct swm_width_preset {
    double value; /* fraction (0.0..1.0) or logical pixels if is_px */
    bool is_px;
};

struct swm_workspace;

struct swm_view {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_toplevel;
    struct wl_resource *xdg_decoration;

    struct swm_column *column;
    struct wl_list link; /* swm_column.views */

    char *title;
    char *app_id;

    bool mapped;
    bool configured;
    uint32_t last_configure_serial;
    int32_t last_cfg_w;
    int32_t last_cfg_h;
    bool last_cfg_active;
    bool has_sent_cfg;

    /* Client-reported window geometry offset (CSD shadows, if any) */
    int32_t geom_x, geom_y, geom_w, geom_h;
    bool has_geom;

    /* Computed logical coordinates in workspace-local strip space (snapped to physical grid) */
    double x;
    double y;
    double w;
    double h;
};

struct swm_column {
    struct swm_workspace *ws;
    struct wl_list link;  /* swm_workspace.columns */
    struct wl_list views; /* struct swm_view */
    int view_count;

    struct swm_width_preset width_spec;
    int width_preset_idx;

    /* Computed logical x & width in strip space */
    double x;
    double w;
};

struct swm_workspace {
    struct wl_list link;    /* swm_layout.workspaces */
    struct wl_list columns; /* struct swm_column */
    int column_count;
    int index;              /* Vertical slot index (0, 1, ...) */
    struct swm_view *focused;
    struct swm_spring cam_x;
};

struct swm_layout {
    struct wl_list workspaces;
    int workspace_count;
    struct swm_workspace *active_ws;

    struct swm_spring cam_y;         /* Vertical workspace camera (logical px) */
    struct swm_spring overview_zoom; /* 1.0 = normal, ~0.48 = Scale Windows overview */
    bool overview_active;

    enum swm_center_mode center_mode;
    struct swm_width_preset width_presets[SWM_MAX_WIDTH_PRESETS];
    int width_preset_count;

    double viewport_w;
    double viewport_h;
    double scale;         /* Output scale factor (supports fractional e.g. 1.25, 1.5) */
    double gap;           /* Gap between columns/views in logical px */
    double outer_margin;  /* Vertical & edge margin in logical px */
    double focus_ring_w;  /* Focus ring width in logical px */
    double corner_radius; /* Window corner radius in logical px */

    /* Ephemeral strip minimap fade state (0.0..1.0) */
    double minimap_alpha;
    uint64_t last_scroll_ns;
};

void swm_layout_init(struct swm_layout *l, double vw, double vh, double scale);
void swm_layout_finish(struct swm_layout *l);
void swm_layout_apply_config(struct swm_layout *l, const struct swm_config *cfg);
void swm_layout_resize_viewport(struct swm_layout *l, double vw, double vh, double scale);
double swm_snap_px(double logical, double scale);
struct swm_view *swm_layout_focused_view(const struct swm_layout *l);
void swm_layout_recompute(struct swm_layout *l);
void swm_layout_add_view(struct swm_layout *l, struct swm_view *view);
void swm_layout_remove_view(struct swm_layout *l, struct swm_view *view);
void swm_layout_focus_dir(struct swm_layout *l, int dir);
void swm_layout_focus_vert(struct swm_layout *l, int dir);
void swm_layout_switch_workspace(struct swm_layout *l, int dir);
void swm_layout_move_column(struct swm_layout *l, int dir);
void swm_layout_move_to_workspace(struct swm_layout *l, int dir);
void swm_layout_consume_window(struct swm_layout *l);
void swm_layout_expel_window(struct swm_layout *l);
void swm_layout_cycle_width(struct swm_layout *l);
void swm_layout_center_column(struct swm_layout *l);
void swm_layout_toggle_overview(struct swm_layout *l);
void swm_layout_set_overview(struct swm_layout *l, bool active);
void swm_layout_scroll_delta(struct swm_layout *l, double dx);
void swm_layout_ensure_focused_visible(struct swm_layout *l);
void swm_layout_focus_view(struct swm_layout *l, struct swm_view *view);
struct swm_view *swm_layout_view_at(struct swm_layout *l, double screen_x, double screen_y,
                                    double *out_sx, double *out_sy);
bool swm_layout_is_column_visible(const struct swm_layout *l, const struct swm_column *col);
bool swm_layout_tick(struct swm_layout *l, double dt_sec, uint64_t now_ns, int *out_next_ms);

/* ---------- Render Scene Description (Backend/Renderer Agnostic) ---------- */

struct swm_render_item {
    struct swm_surface *surface;
    float x, y, w, h; /* Physical screen coordinates */
    float radius;
    bool focused;
};

/* ---------- Backend Interface (Nested Wayland now; DRM/KMS in Phase 2) ---------- */

struct swm_backend_ops {
    void (*destroy)(struct swm_backend *backend);
    void *(*get_wl_display)(struct swm_backend *backend);
    void *(*get_wl_surface)(struct swm_backend *backend);
    void (*request_frame)(struct swm_backend *backend);
};

struct swm_backend {
    const struct swm_backend_ops *ops;
    struct swm_server *server;
};

/* ---------- Config & Keybindings ---------- */

enum swm_mod_bit {
    SWM_MOD_ALT   = 1u << 0,
    SWM_MOD_SUPER = 1u << 1,
    SWM_MOD_SHIFT = 1u << 2,
    SWM_MOD_CTRL  = 1u << 3,
};

enum swm_action_type {
    SWM_ACT_NONE = 0,
    SWM_ACT_SPAWN,
    SWM_ACT_FOCUS_LEFT,
    SWM_ACT_FOCUS_RIGHT,
    SWM_ACT_FOCUS_UP,
    SWM_ACT_FOCUS_DOWN,
    SWM_ACT_WORKSPACE_UP,
    SWM_ACT_WORKSPACE_DOWN,
    SWM_ACT_MOVE_LEFT,
    SWM_ACT_MOVE_RIGHT,
    SWM_ACT_MOVE_WS_UP,
    SWM_ACT_MOVE_WS_DOWN,
    SWM_ACT_CONSUME_WINDOW,
    SWM_ACT_EXPEL_WINDOW,
    SWM_ACT_CYCLE_WIDTH,
    SWM_ACT_CENTER_COLUMN,
    SWM_ACT_TOGGLE_OVERVIEW,
    SWM_ACT_CLOSE,
    SWM_ACT_SHOW_HOTKEYS,
    SWM_ACT_RELOAD_CONFIG,
    SWM_ACT_QUIT,
};

enum swm_edge_zone {
    SWM_EDGE_NONE = 0,
    SWM_EDGE_TOP_LEFT,
    SWM_EDGE_TOP_RIGHT,
    SWM_EDGE_BOTTOM_LEFT,
    SWM_EDGE_BOTTOM_RIGHT,
    SWM_EDGE_LEFT,
    SWM_EDGE_RIGHT,
    SWM_EDGE_TOP,
    SWM_EDGE_BOTTOM,
};

#define SWM_MAX_BINDS      128
#define SWM_MAX_EDGE_BINDS 16

struct swm_keybind {
    uint32_t mods;
    xkb_keysym_t sym; /* Normalized lowercase via xkb_keysym_to_lower */
    enum swm_action_type action;
    char *arg;        /* Optional command string for SWM_ACT_SPAWN */
};

struct swm_edge_bind {
    enum swm_edge_zone zone;
    enum swm_action_type action;
    char *arg;
};

struct swm_config {
    uint32_t mod_mask; /* Default modifier represented by "Mod" (Alt in nested, Super on TTY) */
    enum swm_center_mode center_mode;
    struct swm_width_preset width_presets[SWM_MAX_WIDTH_PRESETS];
    int width_preset_count;
    int edge_dwell_ms;

    struct swm_keybind binds[SWM_MAX_BINDS];
    int bind_count;
    struct swm_edge_bind edge_binds[SWM_MAX_EDGE_BINDS];
    int edge_bind_count;
    char *path;
};

void swm_config_init_defaults(struct swm_config *cfg);
void swm_config_free(struct swm_config *cfg);
bool swm_config_load_file(struct swm_config *cfg, const char *path);
bool swm_config_load_auto(struct swm_config *cfg, const char *override_path);
bool swm_config_reload(struct swm_config *cfg);
const struct swm_keybind *swm_config_match_bind(const struct swm_config *cfg,
                                                uint32_t mods, xkb_keysym_t sym);
const struct swm_edge_bind *swm_config_match_edge(const struct swm_config *cfg,
                                                  enum swm_edge_zone zone);

/* ---------- Seat & Input ---------- */

struct swm_seat_client {
    struct wl_resource *seat;
    struct wl_resource *keyboard;
    struct wl_resource *pointer;
    struct wl_list link;
};

struct swm_server {
    struct wl_display *display;
    struct wl_event_loop *loop;
    const char *socket_name;
    bool running;

    /* Wayland globals */
    struct wl_global *compositor_global;
    struct wl_global *subcompositor_global;
    struct wl_global *output_global;
    struct wl_global *seat_global;
    struct wl_global *xdg_wm_base_global;
    struct wl_global *xdg_decoration_global;
    struct wl_global *dmabuf_global;

    /* Active objects */
    struct wl_list surfaces;
    struct wl_list seat_clients;
    struct wl_list outputs;

    /* Keyboard state (XKB) */
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    int xkb_keymap_fd;
    uint32_t xkb_keymap_size;
    uint32_t mods_depressed;
    uint32_t mods_latched;
    uint32_t mods_locked;
    uint32_t mods_group;

    /* Pointer state */
    double pointer_x;
    double pointer_y;
    struct swm_view *pointer_focus;
    struct swm_view *keyboard_focus;

    /* Core subsystems */
    struct swm_config config;
    struct swm_layout layout;
    struct swm_backend *backend;
    struct swm_vk *vk;

    /* Frame pacing / redraw scheduling */
    struct wl_event_source *frame_timer;
    bool needs_redraw;
    uint64_t last_frame_ns;

    /* Hotkey help overlay */
    bool show_hotkeys;
    bool overlay_dirty;

    /* Enlightenment-style hot-edge dwell state */
    struct wl_event_source *edge_timer;
    enum swm_edge_zone active_edge;
    bool edge_fired;
};

/* ---------- Module Entry Points ---------- */

/* backend_nested.c / actions */
void swm_execute_action(struct swm_server *s, enum swm_action_type action, const char *arg);
void swm_configure_all_views(struct swm_server *s);

/* wl_core.c */
bool swm_wl_core_init(struct swm_server *s);
void swm_wl_core_finish(struct swm_server *s);
void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view);
void swm_seat_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state);
void swm_seat_send_modifiers(struct swm_server *s);
void swm_seat_pointer_motion(struct swm_server *s, uint32_t time_ms, double x, double y);
void swm_seat_pointer_button(struct swm_server *s, uint32_t time_ms, uint32_t button, uint32_t state);
void swm_seat_pointer_axis(struct swm_server *s, uint32_t time_ms, uint32_t axis, double value);
void swm_surface_send_frame_done(struct swm_surface *surf, uint32_t time_ms);

/* xdg_shell.c */
bool swm_xdg_shell_init(struct swm_server *s);
void swm_view_configure(struct swm_view *view);
void swm_view_close(struct swm_view *view);

/* dmabuf.c */
bool swm_dmabuf_init(struct swm_server *s);
bool swm_buffer_is_dmabuf(struct wl_resource *buffer_res);
struct swm_dmabuf *swm_dmabuf_from_resource(struct wl_resource *buffer_res);

/* backend_nested.c */
struct swm_backend *swm_backend_nested_create(struct swm_server *s, int width, int height);
void swm_handle_compositor_key(struct swm_server *s, uint32_t key, uint32_t state,
                               xkb_keysym_t sym, uint32_t mods);

/* vk_render.c */
struct swm_vk *swm_vk_create_wayland(void *wl_display, void *wl_surface,
                                     uint32_t width, uint32_t height);
void swm_vk_destroy(struct swm_vk *vk);
bool swm_vk_resize(struct swm_vk *vk, uint32_t width, uint32_t height);
void swm_vk_retire_texture(struct swm_vk *vk, struct swm_vk_texture *tex);
bool swm_vk_upload_shm(struct swm_vk *vk, struct swm_surface *surf,
                       const void *pixels, uint32_t width, uint32_t height,
                       uint32_t stride, uint32_t shm_format);
bool swm_vk_import_dmabuf(struct swm_vk *vk, struct swm_surface *surf,
                          struct swm_dmabuf *dma);
bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height);
bool swm_vk_render_frame(struct swm_vk *vk, struct swm_server *s);

/* overlay.c */
void swm_overlay_rebuild(struct swm_server *s);
void swm_overlay_format_bind(const struct swm_keybind *b, char *key_buf, size_t key_sz,
                             char *act_buf, size_t act_sz);

/* main.c */
void swm_schedule_redraw(struct swm_server *s);
void swm_spawn_cmd(struct swm_server *s, const char *cmd);

#endif /* SCROLLWM_SERVER_H */
