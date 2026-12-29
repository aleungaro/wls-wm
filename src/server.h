#ifndef SCROLLWM_SERVER_H
#define SCROLLWM_SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#define SWM_VERSION_MAJOR 0
#define SWM_VERSION_MINOR 22
#define SWM_VERSION_PATCH 0
#define SWM_VERSION "0.22.0"

/* Forward declarations */
struct swm_server;
struct swm_config;
struct swm_surface;
struct swm_view;
struct swm_popup;
struct swm_layer_surface;
struct swm_lock_surface;
struct swm_data_source;
struct swm_data_offer;
struct swm_data_control_source;
struct swm_text_input;
struct swm_input_method;
struct swm_im_popup;
struct swm_syncobj_surface;
struct swm_syncobj_release;
struct swm_column;
struct swm_workspace;
struct swm_vk;
struct swm_vk_texture;
struct swm_backend;
struct swm_ipc;

/* ---------- Timing ---------- */

static inline uint64_t swm_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint32_t swm_now_ms(void) {
    return (uint32_t)(swm_now_ns() / 1000000ULL);
}

/* ---------- Structured Logging (Zero-Dep) ---------- */

enum swm_log_level {
    SWM_LOG_ERROR = 0,
    SWM_LOG_WARN  = 1,
    SWM_LOG_INFO  = 2,
    SWM_LOG_DEBUG = 3,
};

void swm_log_init(const char *env_level, const char *log_path);
void swm_log_finish(void);
void swm_log_set_level(enum swm_log_level level);
enum swm_log_level swm_log_get_level(void);
bool swm_log_parse_level(const char *str, enum swm_log_level *out);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
void swm_log(enum swm_log_level level, const char *tag, const char *fmt, ...);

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
#define SWM_MAX_SURFACES_PER_CLIENT 256
#define SWM_MAX_DMABUFS_PER_CLIENT  256

struct swm_dmabuf {
    struct swm_server *server;
    struct wl_client *client;
    struct wl_list link; /* swm_server.dmabufs */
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

    /* Cached DRM framebuffer ID for zero-copy fullscreen Direct Scanout */
    uint32_t drm_fb_id;
    int drm_fd;
    bool drm_scanout_failed;
    int scanout_refs;
    bool release_pending;
    struct swm_syncobj_release *pending_syncobj_release;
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
    int32_t pending_dmg_x1, pending_dmg_y1, pending_dmg_x2, pending_dmg_y2;
    bool pending_dmg_has_rect;
    bool pending_dmg_full;
    struct wl_list pending_frame_cbs;

    /* Accumulated damage for deferred SHM uploads */
    int32_t deferred_dmg_x1, deferred_dmg_y1, deferred_dmg_x2, deferred_dmg_y2;
    bool deferred_dmg_has_rect;
    bool deferred_dmg_full;

    /* Committed current state */
    struct wl_resource *current_buffer;
    struct wl_listener current_buf_destroy;
    bool has_buffer;
    int32_t width;
    int32_t height;
    int32_t buffer_scale;
    bool is_opaque;
    bool is_y_inverted;
    bool sent_output_enter;
    bool buffer_dirty;
    bool current_buf_released;
    uint64_t last_frame_done_ns;
    struct wl_list frame_cbs;

    /* Subsurface hierarchy (ordered back-to-front in parent->subsurfaces) */
    struct swm_surface *parent;
    struct wl_resource *subsurface_res;
    struct wl_list subsurfaces;
    struct wl_list sub_link;
    int32_t sub_x, sub_y;
    int32_t pending_sub_x, pending_sub_y;
    bool sub_pos_dirty;

    /* Renderer texture cache (owned by surface if vk_tex_owned, else borrowed from swm_dmabuf) */
    struct swm_vk_texture *vk_tex;
    bool vk_tex_owned;

    /* Fractional scale, viewporter & explicit sync extensions (double-buffered on commit) */
    struct wl_resource *fractional_scale_res;
    struct wl_resource *viewport_res;
    struct swm_syncobj_surface *syncobj;
    double vp_src_x, vp_src_y, vp_src_w, vp_src_h;
    bool has_vp_src;
    int32_t vp_dst_w;
    int32_t vp_dst_h;
    bool has_vp_dst;
    double pending_vp_src_x, pending_vp_src_y, pending_vp_src_w, pending_vp_src_h;
    bool pending_has_vp_src;
    int32_t pending_vp_dst_w;
    int32_t pending_vp_dst_h;
    bool pending_has_vp_dst;
    bool pending_vp_src_dirty;
    bool pending_vp_dst_dirty;

    /* Opaque & input regions (double-buffered on commit) */
    bool has_opaque_region;
    bool opaque_empty;
    int32_t opaque_x1, opaque_y1, opaque_x2, opaque_y2;
    bool pending_opaque_dirty;
    bool pending_has_opaque_region;
    bool pending_opaque_empty;
    int32_t pending_opaque_x1, pending_opaque_y1, pending_opaque_x2, pending_opaque_y2;

    bool has_input_region;
    bool input_empty;
    int32_t input_x1, input_y1, input_x2, input_y2;
    bool pending_input_dirty;
    bool pending_has_input_region;
    bool pending_input_empty;
    int32_t pending_input_x1, pending_input_y1, pending_input_x2, pending_input_y2;

    /* Optional role back-pointers (mutually exclusive) */
    bool xdg_surface_bound;
    struct swm_view *view;
    struct swm_popup *popup;
    struct swm_layer_surface *layer_surface;
    struct swm_lock_surface *lock_surface;
    struct swm_im_popup *im_popup;
};

static inline bool swm_surface_has_role(const struct swm_surface *surf) {
    return surf && (surf->xdg_surface_bound || surf->view || surf->popup ||
                    surf->layer_surface || surf->lock_surface ||
                    surf->subsurface_res || surf->im_popup);
}

static inline bool swm_surface_contains_input_point(const struct swm_surface *surf,
                                                    double sx, double sy) {
    if (!surf || !surf->has_input_region) return true;
    if (surf->input_empty) return false;
    return sx >= (double)surf->input_x1 && sx < (double)surf->input_x2 &&
           sy >= (double)surf->input_y1 && sy < (double)surf->input_y2;
}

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
    uint32_t id;
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_toplevel;
    struct wl_resource *xdg_decoration;

    struct swm_column *column;
    struct swm_workspace *float_ws; /* Owning workspace if floating && !sticky */
    struct swm_view *parent_view;   /* Optional xdg_toplevel parent (modal/dialog) */
    struct wl_list link;            /* swm_column.views OR swm_layout.floating_views */

    char *title;
    char *app_id;

    bool mapped;
    bool configured;
    bool rules_applied;
    bool floating;
    bool sticky;
    bool fullscreen;
    bool float_maximized;
    bool urgent;
    bool in_scratchpad;
    bool scratchpad_hidden;
    double saved_float_x, saved_float_y, saved_float_w, saved_float_h;
    uint32_t last_configure_serial;
    int32_t last_cfg_w;
    int32_t last_cfg_h;
    bool last_cfg_active;
    bool last_cfg_fullscreen;
    bool last_cfg_maximized;
    bool last_cfg_floating;
    bool last_cfg_suspended;
    bool has_sent_cfg;

    /* Client-reported window geometry offset (CSD shadows, double-buffered on commit) */
    int32_t geom_x, geom_y, geom_w, geom_h;
    bool has_geom;
    int32_t pending_geom_x, pending_geom_y, pending_geom_w, pending_geom_h;
    bool pending_has_geom;
    bool pending_geom_dirty;

    /* Client-declared xdg_toplevel size constraints (0 = unbounded) */
    int32_t min_w, min_h;
    int32_t max_w, max_h;

    /* Computed logical coordinates (strip space if tiled, viewport space if floating/sticky) */
    double x;
    double y;
    double w;
    double h;
};

/* ---------- XDG Popups (Menus, Omnibox Dropdowns, Tooltips) ---------- */

struct swm_popup {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_popup;
    struct swm_view *parent_view;
    struct swm_popup *parent_popup;
    struct swm_layer_surface *parent_layer;
    struct wl_list link; /* swm_server.popups (back-to-front) */

    int32_t rel_x, rel_y;
    int32_t w, h;
    int32_t geom_x, geom_y, geom_w, geom_h;
    bool has_geom;
    int32_t pending_geom_x, pending_geom_y, pending_geom_w, pending_geom_h;
    bool pending_has_geom;
    bool pending_geom_dirty;
    double screen_x, screen_y;
    bool configured;
    bool mapped;
    bool grabbed;
};

struct swm_im_popup {
    struct swm_server *server;
    struct swm_input_method *im;
    struct swm_surface *surface;
    struct wl_resource *resource;
    struct wl_list link; /* server->im_popups */
    bool mapped;
};

/* ---------- Layer Shell Surfaces (External Shelves: Waybar, Fuzzel, Eww) ---------- */

struct swm_layer_surface {
    struct swm_server *server;
    struct swm_surface *surface;
    struct wl_resource *resource;
    struct wl_list link; /* swm_server.layer_surfaces */

    uint32_t layer;  /* 0=bg, 1=bottom, 2=top, 3=overlay */
    uint32_t anchor; /* bitmask: 1=top, 2=bottom, 4=left, 8=right */
    uint32_t req_w;
    uint32_t req_h;
    int32_t exclusive_zone;
    int32_t margin_top, margin_right, margin_bottom, margin_left;
    uint32_t kb_interactivity; /* 0=none, 1=exclusive, 2=on_demand */

    /* Double-buffered pending state (latched on wl_surface.commit) */
    uint32_t pending_layer;
    uint32_t pending_anchor;
    uint32_t pending_req_w;
    uint32_t pending_req_h;
    int32_t pending_exclusive_zone;
    int32_t pending_margin_top, pending_margin_right, pending_margin_bottom, pending_margin_left;
    uint32_t pending_kb_interactivity;
    bool pending_dirty;

    char *namespace;
    char output_name[32]; /* Empty = primary output; non-empty = secondary wl_output head name */

    bool configured;
    bool mapped;
    uint32_t last_cfg_w;
    uint32_t last_cfg_h;

    /* Computed logical screen geometry */
    double x, y, w, h;
};

struct swm_column {
    struct swm_workspace *ws;
    struct wl_list link;  /* swm_workspace.columns */
    struct wl_list views; /* struct swm_view */
    int view_count;

    struct swm_width_preset width_spec;
    struct swm_width_preset saved_width_spec;
    int width_preset_idx;
    bool maximized;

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

    /* Floating & sticky PiP windows (z-ordered front-to-back, head = topmost) */
    struct wl_list floating_views;
    struct swm_view *focused_floating;
    struct swm_view *scratchpad_view;
#define SWM_MAX_SCRATCHPAD 16
    struct swm_view *scratchpad_views[SWM_MAX_SCRATCHPAD];
    int scratchpad_count;
    int scratchpad_idx;
    struct swm_view *cached_fullscreen_view;

    /* Exclusive struts reserved by wlr-layer-shell shelves */
    double strut_top;
    double strut_bottom;
    double strut_left;
    double strut_right;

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
void swm_layout_add_floating(struct swm_layout *l, struct swm_view *view,
                             double w, double h, bool sticky);
void swm_layout_add_floating_over_parent(struct swm_layout *l, struct swm_view *view,
                                         double w, double h);
void swm_layout_clear_parent_view(struct swm_layout *l, const struct swm_view *target);
void swm_layout_remove_view(struct swm_layout *l, struct swm_view *view);
void swm_layout_toggle_floating(struct swm_layout *l);
void swm_layout_toggle_sticky(struct swm_layout *l);
void swm_layout_toggle_scratchpad(struct swm_layout *l);
void swm_layout_scratchpad_add(struct swm_layout *l);
void swm_layout_scratchpad_next(struct swm_layout *l);
void swm_layout_unscratchpad(struct swm_layout *l);
struct swm_view *swm_layout_find_view_by_id(const struct swm_layout *l, uint32_t id);
void swm_layout_apply_view_rules(struct swm_layout *l, const struct swm_config *cfg,
                                 struct swm_view *view);
void swm_layout_focus_dir(struct swm_layout *l, int dir);
void swm_layout_focus_vert(struct swm_layout *l, int dir);
void swm_layout_switch_workspace(struct swm_layout *l, int dir);
bool swm_layout_focus_workspace(struct swm_layout *l, int index);
bool swm_layout_focus_column(struct swm_layout *l, int index);
void swm_layout_move_column(struct swm_layout *l, int dir);
void swm_layout_move_to_workspace(struct swm_layout *l, int dir);
bool swm_layout_move_to_workspace_index(struct swm_layout *l, int index);
void swm_layout_consume_window(struct swm_layout *l);
void swm_layout_expel_window(struct swm_layout *l);
void swm_layout_cycle_width(struct swm_layout *l);
void swm_layout_maximize_column(struct swm_layout *l);
void swm_layout_set_view_maximized(struct swm_layout *l, struct swm_view *view, bool maximized);
void swm_layout_toggle_fullscreen(struct swm_layout *l);
void swm_layout_set_fullscreen(struct swm_layout *l, struct swm_view *view, bool fullscreen);
struct swm_view *swm_layout_fullscreen_view(const struct swm_layout *l);
struct swm_view *swm_layout_fullscreen_view_for_ws(const struct swm_layout *l,
                                                   const struct swm_workspace *ws);
void swm_layout_resize_focused(struct swm_layout *l, double dw, double dh);
void swm_layout_resize_view(struct swm_layout *l, struct swm_view *view, double new_w, double new_h);
void swm_layout_center_column(struct swm_layout *l);
void swm_layout_toggle_overview(struct swm_layout *l);
void swm_layout_set_overview(struct swm_layout *l, bool active);
void swm_layout_scroll_delta(struct swm_layout *l, double dx);
void swm_layout_ensure_focused_visible(struct swm_layout *l);
void swm_layout_focus_view(struct swm_layout *l, struct swm_view *view);
struct swm_view *swm_layout_view_at(struct swm_layout *l, double screen_x, double screen_y,
                                    double *out_sx, double *out_sy);
bool swm_layout_is_view_visible(const struct swm_layout *l, const struct swm_view *v);
bool swm_layout_is_column_visible(const struct swm_layout *l, const struct swm_column *col);
bool swm_layout_tick(struct swm_layout *l, double dt_sec, uint64_t now_ns, int *out_next_ms);

/* ---------- Render Scene Description (Backend/Renderer Agnostic) ---------- */

struct swm_render_item {
    struct swm_surface *surface;
    float x, y, w, h; /* Physical screen coordinates */
    float radius;
    bool focused;
};

/* ---------- Backend Interface (Nested Wayland & Bare-Metal DRM/KMS) ---------- */

struct swm_drm_fb_desc {
    int dmabuf_fd;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t offset;
    uint32_t drm_format;
    uint64_t modifier;
};

struct swm_backend_ops {
    void (*destroy)(struct swm_backend *backend);
    void *(*get_wl_display)(struct swm_backend *backend);
    void *(*get_wl_surface)(struct swm_backend *backend);
    void (*get_size)(struct swm_backend *backend, int *out_w, int *out_h);
    void (*prepare_frame)(struct swm_backend *backend);
    void (*request_frame)(struct swm_backend *backend);
    /* Bare-metal DRM/KMS frame lifecycle (NULL for nested Wayland backend) */
    bool (*present_frame)(struct swm_backend *backend);
    bool (*has_hw_cursor)(struct swm_backend *backend);
    void (*update_cursor)(struct swm_backend *backend);
    void (*apply_input_config)(struct swm_backend *backend);
    void (*set_output_power)(struct swm_backend *backend, bool on);
    bool (*switch_output)(struct swm_backend *backend, const char *name);
    const char *(*get_output_name)(struct swm_backend *backend);
    bool (*is_atomic_kms)(struct swm_backend *backend);
    bool (*apply_output_layout)(struct swm_backend *backend);
};

struct swm_backend {
    const struct swm_backend_ops *ops;
    struct swm_server *server;
    bool is_drm;
    bool present_deferred;
};

/* ---------- Config & Keybindings ---------- */

enum swm_mod_bit {
    SWM_MOD_ALT   = 1u << 0,
    SWM_MOD_SUPER = 1u << 1,
    SWM_MOD_SHIFT = 1u << 2,
    SWM_MOD_CTRL  = 1u << 3,
    SWM_MOD_DEFAULT = 1u << 4, /* Symbolic "Mod" resolved to Alt (nested) or Super (DRM) */
};

enum swm_vrr_mode {
    SWM_VRR_AUTO = 0, /* Enable VRR on fullscreen when monitor supports it */
    SWM_VRR_ON   = 1, /* Always enable VRR when supported */
    SWM_VRR_OFF  = 2, /* Never enable VRR */
};

enum swm_backend_pref {
    SWM_BACKEND_AUTO   = 0,
    SWM_BACKEND_NESTED = 1,
    SWM_BACKEND_DRM    = 2,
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
    SWM_ACT_FOCUS_WORKSPACE,
    SWM_ACT_FOCUS_COLUMN,
    SWM_ACT_MOVE_LEFT,
    SWM_ACT_MOVE_RIGHT,
    SWM_ACT_MOVE_WS_UP,
    SWM_ACT_MOVE_WS_DOWN,
    SWM_ACT_MOVE_TO_WORKSPACE,
    SWM_ACT_CONSUME_WINDOW,
    SWM_ACT_EXPEL_WINDOW,
    SWM_ACT_CYCLE_WIDTH,
    SWM_ACT_MAXIMIZE_COLUMN,
    SWM_ACT_TOGGLE_FULLSCREEN,
    SWM_ACT_RESIZE_GROW,
    SWM_ACT_RESIZE_SHRINK,
    SWM_ACT_CENTER_COLUMN,
    SWM_ACT_TOGGLE_FLOATING,
    SWM_ACT_TOGGLE_STICKY,
    SWM_ACT_TOGGLE_SCRATCHPAD,
    SWM_ACT_SCRATCHPAD_ADD,
    SWM_ACT_SCRATCHPAD_NEXT,
    SWM_ACT_UNSCRATCHPAD,
    SWM_ACT_TOGGLE_OVERVIEW,
    SWM_ACT_FOCUS_PREVIOUS,
    SWM_ACT_SWITCH_KB_LAYOUT,
    SWM_ACT_CLOSE,
    SWM_ACT_SHOW_HOTKEYS,
    SWM_ACT_RELOAD_CONFIG,
    SWM_ACT_OUTPUT_OFF,
    SWM_ACT_OUTPUT_ON,
    SWM_ACT_OUTPUT_SCALE,
    SWM_ACT_SWITCH_OUTPUT,
    SWM_ACT_FOCUS_OUTPUT,
    SWM_ACT_MOVE_TO_OUTPUT,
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

#define SWM_MAX_BINDS        128
#define SWM_MAX_EDGE_BINDS   16
#define SWM_MAX_RULES        64
#define SWM_MAX_OUTPUT_RULES 8
#define SWM_MAX_AUTOSTART    16

struct swm_output_rule {
    char name[32];
    bool has_mode;
    int width;
    int height;
    int hz;
    bool has_scale;
    double scale;
    bool has_enabled;
    bool enabled;
};

struct swm_window_rule {
    char *match_app_id; /* Substring match (case-insensitive) */
    char *match_title;  /* Substring match (case-insensitive) */

    bool has_width;
    struct swm_width_preset width;
    bool has_height;
    struct swm_width_preset height;
    bool has_floating;
    bool floating;
    bool has_sticky;
    bool sticky;
    bool has_center;
    bool center;
    bool has_workspace;
    int workspace;
};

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
    bool mod_auto;     /* True when mod = auto (resolves based on active backend) */
    enum swm_backend_pref backend_pref;
    enum swm_vrr_mode vrr_mode;
    bool direct_scanout;
    char *output_name; /* Optional DRM connector name (e.g. "DP-1"), NULL = auto */

    /* libinput pointer/touchpad ergonomics (bare-metal DRM mode) */
    bool natural_scroll;
    bool tap_to_click;
    double accel_speed; /* -1.0 .. 1.0 */
    bool focus_follows_mouse;

    /* Theme colors (0xRRGGBB) */
    uint32_t background_color;
    uint32_t focus_ring_color;
    uint32_t fg_color;
    uint32_t muted_color;
    uint32_t border_color;
    bool has_fg_color;
    bool has_muted_color;
    bool has_border_color;
    char *theme_path;

    /* XKB keyboard layout & repeat rate */
    char *xkb_layout;
    char *xkb_variant;
    char *xkb_options;
    int repeat_rate;   /* keys/sec, default 35, clamp 1..200 */
    int repeat_delay;  /* ms, default 250, clamp 50..2000 */

    bool output_res_auto; /* True when resolution = auto (DRM preferred mode; nested 1280x720) */
    int output_w;      /* Startup resolution width (default 1280) */
    int output_h;      /* Startup resolution height (default 720) */
    int output_hz;     /* Preferred refresh rate in Hz (default 60; used on DRM/KMS) */
    double output_scale; /* Output scale factor (supports fractional e.g. 1.25, 1.5) */

    enum swm_center_mode center_mode;
    struct swm_width_preset width_presets[SWM_MAX_WIDTH_PRESETS];
    int width_preset_count;
    int edge_dwell_ms;
    double gap;           /* Logical gap between columns/windows (0..64) */
    double corner_radius; /* Window corner radius in logical px (0..32) */

    struct swm_keybind binds[SWM_MAX_BINDS];
    int bind_count;
    struct swm_edge_bind edge_binds[SWM_MAX_EDGE_BINDS];
    int edge_bind_count;
    struct swm_window_rule rules[SWM_MAX_RULES];
    int rule_count;
    struct swm_output_rule output_rules[SWM_MAX_OUTPUT_RULES];
    int output_rule_count;
    char *autostart[SWM_MAX_AUTOSTART];
    int autostart_count;
    char *path;
};

void swm_config_init_defaults(struct swm_config *cfg);
void swm_config_free(struct swm_config *cfg);
void swm_config_resolve_mod(struct swm_config *cfg, bool is_drm);
bool swm_config_load_file(struct swm_config *cfg, const char *path);
bool swm_config_load_auto(struct swm_config *cfg, const char *override_path);
bool swm_config_reload(struct swm_config *cfg);
bool swm_config_validate_xkb(const struct swm_config *cfg);
bool swm_config_resolve_default_path(char *out, size_t cap);
const struct swm_keybind *swm_config_match_bind(const struct swm_config *cfg,
                                                uint32_t mods, xkb_keysym_t sym);
const struct swm_edge_bind *swm_config_match_edge(const struct swm_config *cfg,
                                                  enum swm_edge_zone zone);
const struct swm_window_rule *swm_config_match_rule(const struct swm_config *cfg,
                                                    const char *app_id, const char *title);
const struct swm_output_rule *swm_config_match_output_rule(const struct swm_config *cfg,
                                                           const char *name);

/* ---------- Seat & Input ---------- */

struct swm_seat_client {
    struct swm_server *server;
    struct wl_resource *seat;
    struct wl_list keyboards;
    struct wl_list pointers;
    struct wl_list link;
};

#define SWM_CURSOR_SIZE 64

enum swm_cursor_mode {
    SWM_CURSOR_SHAPE = 0,
    SWM_CURSOR_SURFACE = 1,
    SWM_CURSOR_HIDDEN = 2,
};

enum swm_drag_mode {
    SWM_DRAG_NONE = 0,
    SWM_DRAG_MOVE = 1,
    SWM_DRAG_RESIZE = 2,
};

#define SWM_MAX_OUTPUT_SCALES 8
#define SWM_MAX_OUTPUT_HEADS  8
#define SWM_MAX_HEAD_MODES    16

struct swm_output_scale_entry {
    char name[32];
    double scale;
};

struct swm_output_head_mode {
    int32_t width;
    int32_t height;
    int32_t refresh_mhz;
    bool preferred;
};

struct swm_output_head {
    char name[32];
    char description[96];
    char make[48];
    char model[48];
    uint32_t connector_id;
    uint32_t crtc_id;
    int32_t phys_w_mm;
    int32_t phys_h_mm;
    int32_t x;
    int32_t y;
    int32_t transform;
    double scale;
    bool enabled;
    bool focused;
    bool adaptive_sync;
    int active_workspace;
    struct swm_output_head_mode modes[SWM_MAX_HEAD_MODES];
    int mode_count;
    int current_mode_idx;
};

struct swm_extra_output_global {
    struct swm_server *server;
    struct wl_global *global;
    char name[32];
    bool active;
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
    struct wl_global *data_device_mgr_global;
    struct wl_global *xdg_wm_base_global;
    struct wl_global *xdg_decoration_global;
    struct wl_global *layer_shell_global;
    struct wl_global *fractional_scale_global;
    struct wl_global *viewporter_global;
    struct wl_global *dmabuf_global;
    struct wl_global *idle_notifier_global;
    struct wl_global *idle_inhibit_global;
    struct wl_global *session_lock_global;
    struct wl_global *cursor_shape_global;
    struct wl_global *xdg_activation_global;
    struct wl_global *primary_selection_global;
    struct wl_global *screencopy_global;
    struct wl_global *data_control_global;
    struct wl_global *pointer_gestures_global;
    struct wl_global *text_input_global;
    struct wl_global *input_method_global;
    struct wl_global *xdg_output_global;
    struct wl_global *syncobj_global;
    struct wl_global *output_manager_global;

    /* DRM render node device ID (dev_t) for linux-dmabuf v4 feedback & syncobj fd */
    uint64_t drm_dev_id;
    int drm_syncobj_fd;
    int syncobj_timeline_count;
    bool syncobj_mock_mode;

    /* Cached sealed memfd for zwp_linux_dmabuf_feedback_v1 format table */
    int dmabuf_fmt_fd;
    uint32_t dmabuf_fmt_size;
    uint16_t dmabuf_fmt_count;

    /* Multi-output head table (wlr-output-management-unstable-v1 + DRM multi-CRTC) */
    struct swm_output_head output_heads[SWM_MAX_OUTPUT_HEADS];
    struct swm_extra_output_global extra_output_globals[SWM_MAX_OUTPUT_HEADS];
    int output_head_count;
    int active_output_idx;
    struct wl_list output_managers;
    uint32_t output_mgmt_serial;

    /* Session lock state (ext-session-lock-v1) */
    bool session_lock_active;
    bool lock_kb_left;
    bool lock_kb_entered;
    struct wl_resource *session_lock_res;
    struct swm_lock_surface *lock_surface;

    /* Direct scanout bypass tracking (for screencopy freshness) */
    bool direct_scanout_active;

    /* Active objects */
    struct wl_list surfaces;
    struct wl_list dmabufs;
    struct wl_list popups;
    struct wl_list layer_surfaces;
    struct wl_list seat_clients;
    struct wl_list data_devices;
    struct wl_list primary_devices;
    struct wl_list data_control_devices;
    struct wl_list outputs;
    struct wl_list xdg_outputs;
    struct wl_list im_popups;
    struct wl_list idle_notifications;
    struct wl_list idle_inhibitors;
    struct wl_list activation_tokens;
    struct wl_list screencopy_pending;
    struct wl_list swipe_gestures;
    struct wl_list pinch_gestures;
    struct wl_list hold_gestures;
    struct wl_list text_inputs;
    struct swm_input_method *active_im;
    struct swm_surface *text_input_focus;
    struct swm_text_input *active_text_input;
    struct swm_data_source *selection_source;
    struct swm_primary_source *primary_source;
    struct swm_data_control_source *dc_selection_source;
    struct swm_data_control_source *dc_primary_source;

    /* Active wl_data_device drag-and-drop state */
    struct swm_data_source *dnd_source;
    struct swm_surface *dnd_origin;
    struct swm_surface *dnd_icon;
    struct swm_surface *dnd_focus_surface;
    struct swm_data_offer *dnd_offer;
    uint32_t dnd_action;
    bool dnd_accepted;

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

    /* Pointer & focus state */
    double pointer_x;
    double pointer_y;
    uint32_t pressed_buttons;
    uint32_t last_ptr_button_serial;
    struct swm_view *pointer_focus;
    struct swm_view *keyboard_focus;
    struct swm_view *prev_keyboard_focus;
    uint32_t next_view_id;
    struct swm_popup *popup_ptr_focus;
    struct swm_layer_surface *layer_kb_focus;
    struct swm_layer_surface *layer_ptr_focus;

    /* Pointer cursor state (wp_cursor_shape_v1 + wl_pointer.set_cursor) */
    enum swm_cursor_mode cursor_mode;
    uint32_t cursor_shape;
    struct swm_surface *cursor_surface;
    int32_t cursor_hotspot_x;
    int32_t cursor_hotspot_y;
    int32_t cursor_phys_hot_x;
    int32_t cursor_phys_hot_y;
    uint32_t cursor_pixels[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE];
    bool cursor_dirty;

    /* Interactive Mod+Left-Drag (move) and Mod+Right-Drag / xdg_toplevel.resize */
    struct swm_view *drag_view;
    enum swm_drag_mode drag_mode;
    uint32_t drag_edges;
    double drag_off_x;
    double drag_off_y;
    double drag_start_x;
    double drag_start_y;
    double drag_start_view_x;
    double drag_start_view_y;
    double drag_start_w;
    double drag_start_h;

    /* Core subsystems */
    struct swm_config config;
    struct swm_layout layout;
    struct swm_backend *backend;
    struct swm_vk *vk;
    struct swm_ipc *ipc;
    char *ipc_socket_path;

    /* Frame pacing / redraw scheduling (host VBlank callback + fallback timer) */
    struct wl_event_source *frame_timer;
    struct wl_event_source *release_timer;
    bool frame_timer_armed;
    bool release_timer_armed;
    bool needs_redraw;
    bool frame_done_pending;
    bool animating;
    bool configure_pending;
    bool host_frame_pending;
    uint64_t last_frame_ns;
    uint32_t present_retry_ms;

    /* Diagnostics & runtime metrics */
    uint64_t start_time_ns;
    uint64_t diag_vk_device_lost;
    uint64_t diag_vk_timeouts;
    uint64_t diag_flip_timeouts;
    int fatal_exit_code;

    /* Hotkey help overlay */
    bool show_hotkeys;
    bool overlay_dirty;

    /* Per-output remembered scales across switch-output */
    struct swm_output_scale_entry output_scales[SWM_MAX_OUTPUT_SCALES];
    int output_scale_count;

    /* Enlightenment-style hot-edge dwell state */
    struct wl_event_source *edge_timer;
    enum swm_edge_zone active_edge;
    bool edge_fired;
};

/* ---------- Module Entry Points ---------- */

/* actions.c */
enum swm_action_type swm_parse_action_name(const char *name);
void swm_execute_action(struct swm_server *s, enum swm_action_type action, const char *arg);
bool swm_reload_config_atomic(struct swm_server *s);
void swm_configure_all_views(struct swm_server *s);
enum swm_edge_zone swm_detect_edge_zone(const struct swm_layout *l, double x, double y);
void swm_hot_edge_update(struct swm_server *s, double x, double y);
bool swm_handle_mod_button(struct swm_server *s, uint32_t button, uint32_t state, uint32_t mods);

/* wl_core.c */
bool swm_wl_core_init(struct swm_server *s);
void swm_wl_core_finish(struct swm_server *s);
bool swm_seat_reload_xkb(struct swm_server *s);
bool swm_seat_switch_kb_layout(struct swm_server *s);
void swm_seat_set_keyboard_focus(struct swm_server *s, struct swm_view *view);
void swm_seat_set_layer_keyboard_focus(struct swm_server *s, struct swm_layer_surface *ls);
void swm_seat_leave_lock_surface(struct swm_server *s);
void swm_seat_sync_lock_focus(struct swm_server *s, bool locked);
void swm_seat_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state);
void swm_seat_send_modifiers(struct swm_server *s);
void swm_seat_reset_modifiers(struct swm_server *s);
void swm_seat_pointer_motion(struct swm_server *s, uint32_t time_ms, double x, double y);
void swm_seat_pointer_button(struct swm_server *s, uint32_t time_ms, uint32_t button, uint32_t state);
void swm_seat_pointer_axis(struct swm_server *s, uint32_t time_ms, uint32_t axis, double value);
void swm_seat_pointer_axis_ex(struct swm_server *s, uint32_t time_ms, uint32_t axis,
                              double value, uint32_t source, int32_t value120, bool is_stop);
struct wl_resource *swm_seat_active_ptr_surface_res(struct swm_server *s);
bool swm_seat_client_has_keyboard_focus(struct swm_server *s, struct wl_client *client);
bool swm_seat_client_has_pointer_focus(struct swm_server *s, struct wl_client *client);
struct swm_surface *swm_seat_surface_at(struct swm_server *s, double x, double y,
                                        double *out_sx, double *out_sy);
void swm_seat_clear_pointer_focus(struct swm_server *s);
void swm_surfaces_flush_deferred_shm(struct swm_server *s);
void swm_surface_send_frame_done(struct swm_surface *surf, uint32_t time_ms);
void swm_surface_send_output_enter(struct swm_surface *surf);
void swm_output_broadcast_scale(struct swm_server *s);
void swm_output_broadcast_mode(struct swm_server *s);
void swm_outputs_sync_globals(struct swm_server *s);
const char *swm_output_resource_name(struct wl_resource *output_res);
bool swm_output_resource_is_primary(struct wl_resource *output_res);
int swm_output_resource_head_idx(const struct swm_server *s, struct wl_resource *output_res);

/* cursor.c */
void swm_cursor_init(struct swm_server *s);
void swm_cursor_set_shape(struct swm_server *s, uint32_t shape);
void swm_cursor_hide(struct swm_server *s);
void swm_cursor_set_surface(struct swm_server *s, struct swm_surface *surf,
                            int32_t hotspot_x, int32_t hotspot_y);
void swm_cursor_upload_shm(struct swm_server *s, const void *data,
                           int32_t width, int32_t height, int32_t stride,
                           uint32_t shm_format, int32_t buffer_scale);
void swm_cursor_rasterize_shape(uint32_t shape, int scale,
                                uint32_t out_pixels[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE],
                                int32_t *out_hot_x, int32_t *out_hot_y);
void swm_cursor_on_scale_change(struct swm_server *s);

/* data_device.c (wl_data_device_manager v3 clipboard + DnD + zwp_primary_selection_v1 + zwlr_data_control_manager_v1 v2) */
bool swm_data_device_init(struct swm_server *s);
void swm_data_send_selection(struct swm_server *s, struct wl_client *client);
void swm_primary_send_selection(struct swm_server *s, struct wl_client *client);
void swm_data_control_on_lock_change(struct swm_server *s, bool locked);
bool swm_data_mime_valid(const char *mime_type);
bool swm_data_control_can_deliver(const struct swm_server *s);
bool swm_dnd_is_active(const struct swm_server *s);
uint32_t swm_dnd_choose_action(uint32_t src_actions, uint32_t dst_actions,
                               uint32_t dst_preferred);
void swm_dnd_motion(struct swm_server *s, uint32_t time_ms, double x, double y);
void swm_dnd_drop(struct swm_server *s);
void swm_dnd_cancel(struct swm_server *s);
void swm_dnd_on_surface_destroy(struct swm_server *s, struct swm_surface *surf);

/* xdg_shell.c */
bool swm_xdg_shell_init(struct swm_server *s);
void swm_view_configure(struct swm_view *view);
void swm_view_close(struct swm_view *view);
void swm_popup_commit(struct swm_popup *popup);
struct swm_popup *swm_popup_at(struct swm_server *s, double x, double y,
                               double *out_sx, double *out_sy);
void swm_popups_update_positions(struct swm_server *s);
void swm_popups_dismiss_all(struct swm_server *s);

/* layer_shell.c */
bool swm_layer_shell_init(struct swm_server *s);
void swm_layer_arrange(struct swm_server *s);
void swm_layer_surface_commit(struct swm_layer_surface *ls);
struct swm_layer_surface *swm_layer_surface_at(struct swm_server *s, double x, double y,
                                               double *out_sx, double *out_sy);

/* protocols_ext.c, session_lock.c, screencopy.c */
bool swm_protocols_ext_init(struct swm_server *s);
bool swm_session_lock_init(struct swm_server *s);
bool swm_screencopy_init(struct swm_server *s);
void swm_fractional_scale_notify_all(struct swm_server *s);
void swm_xdg_output_send_all(struct swm_server *s, bool send_wl_output_done);
void swm_xdg_output_notify_all(struct swm_server *s);
void swm_idle_notify_activity(struct swm_server *s);
void swm_idle_sync_inhibitors(struct swm_server *s);
int swm_idle_inhibited_rearm_ms(uint32_t timeout_ms);
bool swm_idle_is_inhibited(const struct swm_server *s);
void swm_lock_surface_commit(struct swm_lock_surface *ls);
void swm_lock_surface_reconfigure(struct swm_server *s);
void swm_lock_surface_on_wl_destroy(struct swm_lock_surface *ls);
struct swm_surface *swm_lock_active_surface(const struct swm_server *s);
bool swm_lock_surface_mapped(const struct swm_server *s);
#define SWM_MAX_SCREENCOPY_PENDING 16

bool swm_screencopy_can_queue(const struct swm_server *s);
bool swm_screencopy_clamp_region(int32_t req_x, int32_t req_y, int32_t req_w, int32_t req_h,
                                 double scale, uint32_t out_w, uint32_t out_h,
                                 uint32_t *dst_x, uint32_t *dst_y,
                                 uint32_t *dst_w, uint32_t *dst_h);
bool swm_screencopy_validate_buffer(uint32_t fmt, int32_t w, int32_t h, int32_t stride,
                                    uint32_t expected_w, uint32_t expected_h);
void swm_screencopy_flush_pending(struct swm_server *s);
void swm_screencopy_fail_all(struct swm_server *s);
void swm_screencopy_blend_cursor(uint32_t *dst_pixels, uint32_t dst_stride_bytes,
                                 uint32_t cap_x, uint32_t cap_y,
                                 uint32_t cap_w, uint32_t cap_h,
                                 const uint32_t *cursor_pixels,
                                 int32_t cur_x, int32_t cur_y);
void swm_pointer_gesture_swipe_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers);
void swm_pointer_gesture_swipe_update(struct swm_server *s, uint32_t time_ms, double dx, double dy);
void swm_pointer_gesture_swipe_end(struct swm_server *s, uint32_t time_ms, bool cancelled);
void swm_pointer_gesture_pinch_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers);
void swm_pointer_gesture_pinch_update(struct swm_server *s, uint32_t time_ms,
                                      double dx, double dy, double scale, double rotation);
void swm_pointer_gesture_pinch_end(struct swm_server *s, uint32_t time_ms, bool cancelled);
void swm_pointer_gesture_hold_begin(struct swm_server *s, uint32_t time_ms, uint32_t fingers);
void swm_pointer_gesture_hold_end(struct swm_server *s, uint32_t time_ms, bool cancelled);

/* text_input.c (zwp_text_input_manager_v3 + zwp_input_method_manager_v2) */
bool swm_text_input_init(struct swm_server *s);
void swm_text_input_set_focus(struct swm_server *s, struct swm_surface *surf);
void swm_text_input_on_surface_destroy(struct swm_server *s, struct swm_surface *surf);
void swm_text_input_on_lock_change(struct swm_server *s, bool locked);
bool swm_text_input_has_active_im(const struct swm_server *s);
bool swm_text_input_is_enabled(const struct swm_server *s);
bool swm_text_input_send_key(struct swm_server *s, uint32_t time_ms, uint32_t key, uint32_t state);
bool swm_text_input_send_modifiers(struct swm_server *s);
void swm_text_input_broadcast_keymap(struct swm_server *s);
bool swm_im_popup_get_rect(const struct swm_im_popup *ip,
                           double *out_x, double *out_y,
                           struct swm_surface **out_surf);
void swm_im_popup_commit(struct swm_im_popup *ip);
void swm_im_popup_on_wl_destroy(struct swm_im_popup *ip);
uint32_t swm_text_input_clamp_offset(int32_t offset, size_t text_len);
bool swm_popup_attach_layer(struct wl_resource *popup_res, struct swm_layer_surface *ls);
void swm_popups_dismiss_for_layer(struct swm_server *s, struct swm_layer_surface *ls);

/* dmabuf.c */
bool swm_dmabuf_init(struct swm_server *s);
void swm_dmabuf_finish(struct swm_server *s);
void swm_dmabuf_set_device(struct swm_server *s, uint64_t dev_id);
bool swm_buffer_is_dmabuf(struct wl_resource *buffer_res);
struct swm_dmabuf *swm_dmabuf_from_resource(struct wl_resource *buffer_res);

/* syncobj.c (wp_linux_drm_syncobj_manager_v1 explicit synchronization) */
bool swm_syncobj_init(struct swm_server *s);
bool swm_syncobj_init_mock(struct swm_server *s);
void swm_syncobj_set_drm_fd(struct swm_server *s, int drm_fd);
bool swm_syncobj_surface_commit(struct swm_surface *surf, bool buffer_attached,
                                bool has_buffer, bool is_dmabuf,
                                struct swm_syncobj_release **out_prev_release);
bool swm_syncobj_surface_wait_acquire(struct swm_surface *surf, uint64_t timeout_ns);
void swm_syncobj_release_signal_and_free(struct swm_syncobj_release *rel);
void swm_syncobj_surface_signal_release(struct swm_surface *surf);
void swm_syncobj_surface_on_wl_destroy(struct swm_surface *surf);

/* output_mgmt.c (zwlr_output_manager_v1 v4 multi-output management) */
bool swm_output_mgmt_init(struct swm_server *s);
void swm_output_mgmt_notify_all(struct swm_server *s);

/* backend_nested.c & backend_drm.c */
struct swm_backend *swm_backend_nested_create(struct swm_server *s, int width, int height);
struct swm_backend *swm_backend_drm_create(struct swm_server *s, int width, int height, int hz);
void swm_handle_compositor_key(struct swm_server *s, uint32_t key, uint32_t state,
                               xkb_keysym_t sym, uint32_t mods);

/* v0.17.0 GPU & DRM optimization helpers */
static inline bool swm_vk_use_opaque_pipeline(uint32_t mode, bool is_opaque, float radius) {
    return mode == 0u && is_opaque && radius <= 0.0f;
}

static inline bool swm_drm_scanout_modifier_supported(uint64_t modifier, bool has_drm_mod_ext) {
    /* DRM_FORMAT_MOD_LINEAR == 0, DRM_FORMAT_MOD_INVALID == 0x00ffffffffffffffULL */
    bool is_nonlinear = (modifier != 0ULL && modifier != 0x00ffffffffffffffULL);
    return !is_nonlinear || has_drm_mod_ext;
}

static inline bool swm_vk_should_sync_drm_submit(bool has_foreign_queue_ext, const char *sync_env) {
    /* Vulkan DMA-BUF is strictly explicit-sync; wait on the frame fence before
     * drmModePageFlip unless the user explicitly opts out via WLS_WM_SYNC_SUBMIT=0. */
    if (!has_foreign_queue_ext) return true;
    if (sync_env != NULL && sync_env[0] == '0' && sync_env[1] == '\0') return false;
    return true;
}

/* v0.17.2 DRM input hotplug & suspend/resume recovery helpers */
enum swm_uevent_input_action {
    SWM_UEVENT_INPUT_NONE = 0,
    SWM_UEVENT_INPUT_ADD = 1,
    SWM_UEVENT_INPUT_REMOVE = 2,
    SWM_UEVENT_INPUT_CHANGE = 3,
};

static inline bool swm_input_evdev_name_valid(const char *name) {
    if (!name || strncmp(name, "event", 5) != 0) return false;
    if (name[5] < '0' || name[5] > '9') return false;
    for (size_t i = 6; name[i] != '\0'; i++) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}

static inline bool swm_input_node_same(uint64_t a_dev, uint64_t a_ino, uint64_t a_rdev,
                                       uint64_t b_dev, uint64_t b_ino, uint64_t b_rdev) {
    return a_dev == b_dev && a_ino == b_ino && a_rdev == b_rdev;
}

static inline void swm_input_uevent_parse(const char *buf, size_t len,
                                          bool *out_drm_hotplug,
                                          enum swm_uevent_input_action *out_input_action,
                                          char *out_dev_path, size_t out_dev_path_sz) {
    if (out_drm_hotplug) *out_drm_hotplug = false;
    if (out_input_action) *out_input_action = SWM_UEVENT_INPUT_NONE;
    if (out_dev_path && out_dev_path_sz > 0) out_dev_path[0] = '\0';
    if (!buf || len == 0) return;

    bool is_drm = false;
    bool is_hotplug = false;
    bool is_input = false;
    enum swm_uevent_input_action act = SWM_UEVENT_INPUT_NONE;
    const char *ev_name = NULL;
    size_t ev_name_len = 0;

    size_t pos = 0;
    while (pos < len) {
        const char *tok = buf + pos;
        size_t tlen = 0;
        while (pos + tlen < len && tok[tlen] != '\0') tlen++;
        if (tlen == 13 && memcmp(tok, "SUBSYSTEM=drm", 13) == 0) {
            is_drm = true;
        } else if (tlen == 9 && memcmp(tok, "HOTPLUG=1", 9) == 0) {
            is_hotplug = true;
        } else if (tlen == 15 && memcmp(tok, "SUBSYSTEM=input", 15) == 0) {
            is_input = true;
        } else if (tlen == 10 && memcmp(tok, "ACTION=add", 10) == 0) {
            act = SWM_UEVENT_INPUT_ADD;
        } else if (tlen == 13 && memcmp(tok, "ACTION=remove", 13) == 0) {
            act = SWM_UEVENT_INPUT_REMOVE;
        } else if (tlen == 13 && memcmp(tok, "ACTION=change", 13) == 0) {
            act = SWM_UEVENT_INPUT_CHANGE;
        } else if (tlen > 14 && memcmp(tok, "DEVNAME=input/", 14) == 0) {
            ev_name = tok + 14;
            ev_name_len = tlen - 14;
        }
        pos += tlen + 1;
    }

    if (out_drm_hotplug && is_drm && is_hotplug) {
        *out_drm_hotplug = true;
    }
    if (is_input && act != SWM_UEVENT_INPUT_NONE && ev_name && ev_name_len > 0 &&
        ev_name_len < 64) {
        char name_buf[64];
        memcpy(name_buf, ev_name, ev_name_len);
        name_buf[ev_name_len] = '\0';
        if (swm_input_evdev_name_valid(name_buf)) {
            if (out_input_action) *out_input_action = act;
            if (out_dev_path && out_dev_path_sz > 11 + ev_name_len) {
                memcpy(out_dev_path, "/dev/input/", 11);
                memcpy(out_dev_path + 11, name_buf, ev_name_len + 1);
            }
        }
    }
}

/* vk_render.c */
struct swm_vk *swm_vk_create_wayland(void *wl_display, void *wl_surface,
                                     uint32_t width, uint32_t height);
struct swm_vk *swm_vk_create_drm(int drm_fd, const struct swm_drm_fb_desc *fbs, uint32_t fb_count);
void swm_vk_set_server(struct swm_vk *vk, struct swm_server *s);
bool swm_vk_rebind_drm_fbs(struct swm_vk *vk, const struct swm_drm_fb_desc *fbs, uint32_t fb_count);
void swm_vk_destroy(struct swm_vk *vk);
bool swm_vk_resize(struct swm_vk *vk, uint32_t width, uint32_t height);
void swm_vk_retire_texture(struct swm_vk *vk, struct swm_vk_texture *tex);
bool swm_vk_defer_buffer_release(struct swm_vk *vk, struct wl_resource *buf_res);
bool swm_vk_defer_buffer_release_ex(struct swm_vk *vk, struct wl_resource *buf_res,
                                    struct swm_syncobj_release *syncobj_rel);
bool swm_vk_has_pending_releases(const struct swm_vk *vk);
void swm_vk_poll_releases(struct swm_vk *vk);
void swm_vk_reclaim_idle_memory(struct swm_vk *vk, uint64_t now_ns);
void swm_vk_wait_last_drm_frame(struct swm_vk *vk);
int swm_vk_get_dmabuf_modifiers(const struct swm_vk *vk, uint32_t fourcc,
                                uint64_t *out_mods, int max_mods);
bool swm_vk_upload_shm(struct swm_vk *vk, struct swm_surface *surf,
                       const void *pixels, uint32_t width, uint32_t height,
                       uint32_t stride, uint32_t shm_format,
                       int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h,
                       bool full_damage);
bool swm_vk_import_dmabuf(struct swm_vk *vk, struct swm_surface *surf,
                          struct swm_dmabuf *dma);
bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height);
bool swm_vk_render_frame(struct swm_vk *vk, struct swm_server *s);
bool swm_vk_render_drm_frame(struct swm_vk *vk, struct swm_server *s, uint32_t fb_idx);
bool swm_vk_render_drm_frame_ex(struct swm_vk *vk, struct swm_server *s, uint32_t fb_idx,
                                int *out_fence_fd);
int swm_vk_add_drm_target(struct swm_vk *vk, const struct swm_drm_fb_desc *fbs, uint32_t fb_count);
void swm_vk_remove_drm_target(struct swm_vk *vk, int target_id);
bool swm_vk_render_drm_target(struct swm_vk *vk, struct swm_server *s, int target_id,
                              uint32_t fb_idx, int ws_index, double out_scale,
                              const char *output_name);
bool swm_vk_get_extent(const struct swm_vk *vk, uint32_t *out_w, uint32_t *out_h);
bool swm_vk_readback_region(struct swm_vk *vk, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h,
                            void *dst_pixels, uint32_t dst_stride);

/* overlay.c */
void swm_overlay_rebuild(struct swm_server *s);
void swm_overlay_format_bind(const struct swm_keybind *b, char *key_buf, size_t key_sz,
                             char *act_buf, size_t act_sz);

/* ipc.c (Unix domain socket NDJSON IPC for bars & wls-wm-msg) */
typedef bool (*swm_ipc_action_fn)(struct swm_server *s, const char *action, const char *arg);
bool swm_ipc_init(struct swm_server *s, const char *override_path, swm_ipc_action_fn on_action);
void swm_ipc_finish(struct swm_server *s);
void swm_ipc_mark_dirty(struct swm_server *s);
void swm_ipc_flush(struct swm_server *s);
size_t swm_ipc_format_state(const struct swm_server *s, char *buf, size_t cap);
size_t swm_ipc_format_windows(const struct swm_server *s, char *buf, size_t cap);
size_t swm_ipc_format_diagnostics(const struct swm_server *s, char *buf, size_t cap);
size_t swm_drm_format_connector_name(uint32_t connector_type, uint32_t connector_type_id,
                                     char *buf, size_t cap);
void swm_output_scale_remember(struct swm_server *s, const char *name, double scale);
bool swm_output_scale_lookup(const struct swm_server *s, const char *name, double *out_scale);

static inline uint64_t swm_syncobj_budget_remaining(uint64_t deadline_ns, uint64_t now_ns) {
    return (deadline_ns > now_ns) ? (deadline_ns - now_ns) : 0ULL;
}

static inline uint32_t swm_present_backoff_next(uint32_t cur_ms) {
    if (cur_ms == 0u) return 2u;
    uint32_t next = cur_ms * 2u;
    return next > 100u ? 100u : next;
}

static inline uint32_t swm_vk_retire_pick_slot(uint32_t busy_mask,
                                               uint32_t last_rendered_frame_idx,
                                               uint32_t max_frames) {
    if (max_frames == 0u) return 0u;
    uint32_t last = last_rendered_frame_idx % max_frames;
    if ((busy_mask & (1u << last)) != 0u) return last;
    for (uint32_t i = 0u; i < max_frames; i++) {
        if ((busy_mask & (1u << i)) != 0u) return i;
    }
    return last;
}

static inline bool swm_vk_retire_should_destroy(uint32_t *fence_mask,
                                                uint32_t signaled_mask,
                                                bool extra_targets_idle) {
    if (!fence_mask) return extra_targets_idle;
    *fence_mask &= ~signaled_mask;
    return (*fence_mask == 0u) && extra_targets_idle;
}

/* main.c */
static inline void swm_pacing_schedule_redraw(struct swm_server *s) {
    if (!s || !s->frame_timer) return;
    bool was_pending = s->needs_redraw;
    s->needs_redraw = true;
    if (s->backend && s->backend->present_deferred) {
        return;
    }
    if (!was_pending || !s->frame_timer_armed) {
        /* If waiting for host VBlank, arm a 32ms fallback so redraws can never stall */
        wl_event_source_timer_update(s->frame_timer, s->host_frame_pending ? 32 : 1);
        s->frame_timer_armed = true;
    }
}

static inline void swm_pacing_schedule_frame_done_only(struct swm_server *s) {
    if (!s || !s->frame_timer) return;
    bool was_pending = s->frame_done_pending;
    s->frame_done_pending = true;
    if (s->backend && s->backend->present_deferred) {
        return;
    }
    if (!s->needs_redraw && (!was_pending || !s->frame_timer_armed)) {
        int hz = s->config.output_hz > 0 ? s->config.output_hz : 60;
        int delay_ms = 1000 / hz;
        if (delay_ms < 4) delay_ms = 4;
        wl_event_source_timer_update(s->frame_timer, s->host_frame_pending ? 32 : delay_ms);
        s->frame_timer_armed = true;
    } else if (!s->frame_timer_armed) {
        wl_event_source_timer_update(s->frame_timer, s->host_frame_pending ? 32 : 1);
        s->frame_timer_armed = true;
    }
}

static inline void swm_pacing_schedule_release_poll(struct swm_server *s, bool has_pending) {
    if (!s || !s->release_timer) return;
    if (has_pending) {
        if (!s->release_timer_armed) {
            wl_event_source_timer_update(s->release_timer, 16);
            s->release_timer_armed = true;
        }
    } else if (s->release_timer_armed) {
        wl_event_source_timer_update(s->release_timer, 0);
        s->release_timer_armed = false;
    }
}

void swm_schedule_redraw(struct swm_server *s);
void swm_schedule_frame_done_only(struct swm_server *s);
void swm_on_host_frame_done(struct swm_server *s);
void swm_spawn_cmd(struct swm_server *s, const char *cmd);

#endif /* SCROLLWM_SERVER_H */
