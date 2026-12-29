#include "server.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "cursor-shape-v1-server-protocol.h"

/*
 * Built-in 16x16 pixel-art cursor glyphs (zero external dependencies).
 *   '#' = opaque white fill (0xFFFFFFFF)
 *   'X' = opaque dark outline (0xFF10141C)
 *   '.' = transparent (0x00000000)
 */

struct swm_cursor_glyph {
    int hot_x;
    int hot_y;
    const char *rows[16];
};

static const struct swm_cursor_glyph GLYPH_ARROW = {
    .hot_x = 0, .hot_y = 0,
    .rows = {
        "X...............",
        "XX..............",
        "X#X.............",
        "X##X............",
        "X###X...........",
        "X####X..........",
        "X#####X.........",
        "X######X........",
        "X#######X.......",
        "X########X......",
        "X#####XXXXX.....",
        "X##X##X.........",
        "X#X.X##X........",
        "XX..X##X........",
        "X....X##X.......",
        ".....XXX........",
    },
};

/* Pointing hand (pointer / link selection) */
static const struct swm_cursor_glyph GLYPH_HAND = {
    .hot_x = 5, .hot_y = 0,
    .rows = {
        "....XXX.........",
        "....X#X.........",
        "....X#X.........",
        "....X#X.........",
        "....X#XXXX......",
        "....X#X#X#XXX...",
        ".XXXX#X#X#X#X...",
        "X##XX#######X...",
        "X###X#######X...",
        ".X##########X...",
        "..X#########X...",
        "..X#########X...",
        "...X#######X....",
        "...X#######X....",
        "....X#####X.....",
        "....XXXXXXX.....",
    },
};

/* Text selection I-beam */
static const struct swm_cursor_glyph GLYPH_TEXT = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "....XXX.XXX.....",
        "....X#####X.....",
        "....XX###XX.....",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "....XX###XX.....",
        "....X#####X.....",
        "....XXX.XXX.....",
    },
};

/* Crosshair / cell */
static const struct swm_cursor_glyph GLYPH_CROSSHAIR = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "......XXX.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "XXXXXXX#XXXXXXX.",
        "X#############X.",
        "XXXXXXX#XXXXXXX.",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......XXX.......",
        "................",
    },
};

/* Open hand (grab) */
static const struct swm_cursor_glyph GLYPH_GRAB = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "......XXX.......",
        "....XXX#XXX.....",
        "....X#X#X#XXX...",
        "..XXX#X#X#X#X...",
        "..X#X#X#X#X#X...",
        "..X#X#X#X#X#X...",
        ".XX#########X...",
        "X##X########X...",
        "X###X#######X...",
        ".X##########X...",
        "..X#########X...",
        "..X#########X...",
        "...X#######X....",
        "...X#######X....",
        "....X#####X.....",
        "....XXXXXXX.....",
    },
};

/* Closed fist (grabbing) */
static const struct swm_cursor_glyph GLYPH_GRABBING = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "................",
        "................",
        "................",
        "....XXXXXXXX....",
        "...X##X##X##XX..",
        "..X#X#X#X#X#X#X.",
        "..X###########X.",
        "..X###########X.",
        "..X###########X.",
        "...X#########X..",
        "...X#########X..",
        "....X#######X...",
        "....X#######X...",
        ".....XXXXXXX....",
        "................",
        "................",
    },
};

/* 4-way move / all-scroll */
static const struct swm_cursor_glyph GLYPH_MOVE = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        ".......X........",
        "......X#X.......",
        ".....X###X......",
        "....XX###XX.....",
        "......X#X.......",
        "..X...X#X...X...",
        ".X#XXXX#XXXX#X..",
        "X#############X.",
        ".X#XXXX#XXXX#X..",
        "..X...X#X...X...",
        "......X#X.......",
        "....XX###XX.....",
        ".....X###X......",
        "......X#X.......",
        ".......X........",
        "................",
    },
};

/* Not-allowed / no-drop */
static const struct swm_cursor_glyph GLYPH_NOT_ALLOWED = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "....XXXXXXX.....",
        "..XX#######XX...",
        ".X###XXXXX###X..",
        ".X##X.....XX#X..",
        "X##X..XXX..X##X.",
        "X#X..X###X..X#X.",
        "X#X.X##XX#X.X#X.",
        "X#X.X#X.X#X.X#X.",
        "X#X.X#XX##X.X#X.",
        "X#X..X###X..X#X.",
        "X##X..XXX..X##X.",
        ".X#XX.....X##X..",
        ".X###XXXXX###X..",
        "..XX#######XX...",
        "....XXXXXXX.....",
        "................",
    },
};

/* Wait / progress hourglass */
static const struct swm_cursor_glyph GLYPH_WAIT = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "..XXXXXXXXXXX...",
        "..X#########X...",
        "..XX#######XX...",
        "...X#######X....",
        "....X#####X.....",
        ".....X###X......",
        "......X#X.......",
        "......X#X.......",
        ".....X###X......",
        "....X#####X.....",
        "...X#######X....",
        "..XX#######XX...",
        "..X#########X...",
        "..XXXXXXXXXXX...",
        "................",
        "................",
    },
};

/* Horizontal double arrow (ew / e / w / col resize) */
static const struct swm_cursor_glyph GLYPH_H_RESIZE = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "................",
        "................",
        "................",
        "................",
        "....X.....X.....",
        "...X#X...X#X....",
        "..X##XXXXX##X...",
        ".X###########X..",
        "..X##XXXXX##X...",
        "...X#X...X#X....",
        "....X.....X.....",
        "................",
        "................",
        "................",
        "................",
        "................",
    },
};

/* Vertical double arrow (ns / n / s / row resize) */
static const struct swm_cursor_glyph GLYPH_V_RESIZE = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        ".......X........",
        "......X#X.......",
        ".....X###X......",
        "....X#####X.....",
        "....XX###XX.....",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "......X#X.......",
        "....XX###XX.....",
        "....X#####X.....",
        ".....X###X......",
        "......X#X.......",
        ".......X........",
        "................",
    },
};

/* Diagonal NE-SW resize */
static const struct swm_cursor_glyph GLYPH_NESW_RESIZE = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "................",
        ".........XXXXXX.",
        "..........X###X.",
        "..........X###X.",
        ".........X####X.",
        "........X###X#X.",
        ".......X###X..X.",
        "......X###X.....",
        ".....X###X......",
        ".X..X###X.......",
        ".X#X###X........",
        ".X####X.........",
        ".X###X..........",
        ".X###X..........",
        ".XXXXXX.........",
        "................",
    },
};

/* Diagonal NW-SE resize */
static const struct swm_cursor_glyph GLYPH_NWSE_RESIZE = {
    .hot_x = 7, .hot_y = 7,
    .rows = {
        "................",
        ".XXXXXX.........",
        ".X###X..........",
        ".X###X..........",
        ".X####X.........",
        ".X#X###X........",
        ".X..X###X.......",
        ".....X###X......",
        "......X###X.....",
        ".......X###X..X.",
        "........X###X#X.",
        ".........X####X.",
        "..........X###X.",
        "..........X###X.",
        ".........XXXXXX.",
        "................",
    },
};

/* Zoom in (+) */
static const struct swm_cursor_glyph GLYPH_ZOOM_IN = {
    .hot_x = 6, .hot_y = 6,
    .rows = {
        "...XXXXXXX......",
        "..X#######X.....",
        ".X##XXXXX##X....",
        "X##X..X..X##X...",
        "X#X..X#X..X#X...",
        "X#X.X###X.X#X...",
        "X#X..X#X..X#X...",
        "X##X..X..X##X...",
        ".X##XXXXX##X....",
        "..X#######XX....",
        "...XXXXXX###X...",
        ".........X###X..",
        "..........X###X.",
        "...........X##X.",
        "............XX..",
        "................",
    },
};

/* Zoom out (-) */
static const struct swm_cursor_glyph GLYPH_ZOOM_OUT = {
    .hot_x = 6, .hot_y = 6,
    .rows = {
        "...XXXXXXX......",
        "..X#######X.....",
        ".X##XXXXX##X....",
        "X##X.....X##X...",
        "X#X.......X#X...",
        "X#X.XXXXX.X#X...",
        "X#X.......X#X...",
        "X##X.....X##X...",
        ".X##XXXXX##X....",
        "..X#######XX....",
        "...XXXXXX###X...",
        ".........X###X..",
        "..........X###X.",
        "...........X##X.",
        "............XX..",
        "................",
    },
};

static const struct swm_cursor_glyph *glyph_for_shape(uint32_t shape) {
    switch (shape) {
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER:
        return &GLYPH_HAND;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT:
        return &GLYPH_TEXT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL:
        return &GLYPH_CROSSHAIR;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB:
        return &GLYPH_GRAB;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING:
        return &GLYPH_GRABBING;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL:
        return &GLYPH_MOVE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP:
        return &GLYPH_NOT_ALLOWED;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS:
        return &GLYPH_WAIT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE:
        return &GLYPH_H_RESIZE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE:
        return &GLYPH_V_RESIZE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE:
        return &GLYPH_NESW_RESIZE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE:
        return &GLYPH_NWSE_RESIZE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN:
        return &GLYPH_ZOOM_IN;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT:
        return &GLYPH_ZOOM_OUT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT:
    default:
        return &GLYPH_ARROW;
    }
}

static int cursor_int_scale(const struct swm_server *s) {
    double sc = (s && s->layout.scale > 0.0) ? s->layout.scale : 1.0;
    int isc = (int)llround(sc);
    if (isc < 1) isc = 1;
    /* Preserve crisp 2x cursor on >= 2560px displays even if scale == 1.0 */
    if (isc == 1 && s && s->layout.viewport_w >= 2560) {
        isc = 2;
    }
    if (isc > 3) isc = 3; /* 16 * 3 = 48 <= SWM_CURSOR_SIZE (64) */
    return isc;
}

static void notify_cursor_changed(struct swm_server *s) {
    if (!s) return;
    s->cursor_dirty = true;
    if (s->backend && s->backend->ops && s->backend->ops->update_cursor) {
        s->backend->ops->update_cursor(s->backend);
    }
    /* If software cursor fallback is active on DRM, trigger a redraw */
    if (s->backend && s->backend->is_drm &&
        (!s->backend->ops->has_hw_cursor || !s->backend->ops->has_hw_cursor(s->backend))) {
        swm_schedule_redraw(s);
    }
}

void swm_cursor_rasterize_shape(uint32_t shape, int scale,
                                uint32_t out_pixels[SWM_CURSOR_SIZE * SWM_CURSOR_SIZE],
                                int32_t *out_hot_x, int32_t *out_hot_y) {
    if (!out_pixels) return;
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;

    memset(out_pixels, 0, SWM_CURSOR_SIZE * SWM_CURSOR_SIZE * sizeof(uint32_t));
    const struct swm_cursor_glyph *g = glyph_for_shape(shape);

    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            char c = g->rows[y][x];
            uint32_t col = 0;
            if (c == '#') col = 0xFFFFFFFFu;
            else if (c == 'X') col = 0xFF10141Cu;
            if (!col) continue;
            for (int dy = 0; dy < scale; dy++) {
                int py = y * scale + dy;
                if (py >= SWM_CURSOR_SIZE) break;
                for (int dx = 0; dx < scale; dx++) {
                    int px = x * scale + dx;
                    if (px >= SWM_CURSOR_SIZE) break;
                    out_pixels[py * SWM_CURSOR_SIZE + px] = col;
                }
            }
        }
    }

    if (out_hot_x) *out_hot_x = g->hot_x * scale;
    if (out_hot_y) *out_hot_y = g->hot_y * scale;
}

void swm_cursor_init(struct swm_server *s) {
    if (!s) return;
    s->cursor_mode = SWM_CURSOR_SHAPE;
    s->cursor_shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    s->cursor_surface = NULL;
    s->cursor_hotspot_x = 0;
    s->cursor_hotspot_y = 0;
    swm_cursor_rasterize_shape(s->cursor_shape, cursor_int_scale(s),
                               s->cursor_pixels,
                               &s->cursor_phys_hot_x, &s->cursor_phys_hot_y);
    s->cursor_dirty = true;
}

void swm_cursor_set_shape(struct swm_server *s, uint32_t shape) {
    if (!s) return;
    if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT ||
        shape > WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT) {
        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
    if (s->cursor_mode == SWM_CURSOR_SHAPE && s->cursor_shape == shape) {
        return;
    }
    s->cursor_mode = SWM_CURSOR_SHAPE;
    s->cursor_shape = shape;
    s->cursor_surface = NULL;
    s->cursor_hotspot_x = 0;
    s->cursor_hotspot_y = 0;
    swm_cursor_rasterize_shape(shape, cursor_int_scale(s),
                               s->cursor_pixels,
                               &s->cursor_phys_hot_x, &s->cursor_phys_hot_y);
    notify_cursor_changed(s);
}

void swm_cursor_hide(struct swm_server *s) {
    if (!s) return;
    if (s->cursor_mode == SWM_CURSOR_HIDDEN) return;
    s->cursor_mode = SWM_CURSOR_HIDDEN;
    s->cursor_surface = NULL;
    s->cursor_hotspot_x = 0;
    s->cursor_hotspot_y = 0;
    s->cursor_phys_hot_x = 0;
    s->cursor_phys_hot_y = 0;
    memset(s->cursor_pixels, 0, sizeof(s->cursor_pixels));
    notify_cursor_changed(s);
}

static void cursor_compute_phys_hotspot(struct swm_server *s, int32_t buffer_scale, int mul) {
    int64_t hx = (int64_t)s->cursor_hotspot_x * (int64_t)buffer_scale * (int64_t)mul;
    int64_t hy = (int64_t)s->cursor_hotspot_y * (int64_t)buffer_scale * (int64_t)mul;
    if (hx < 0) hx = 0;
    if (hy < 0) hy = 0;
    if (hx >= SWM_CURSOR_SIZE) hx = SWM_CURSOR_SIZE - 1;
    if (hy >= SWM_CURSOR_SIZE) hy = SWM_CURSOR_SIZE - 1;
    s->cursor_phys_hot_x = (int32_t)hx;
    s->cursor_phys_hot_y = (int32_t)hy;
}

void swm_cursor_upload_shm(struct swm_server *s, const void *data,
                           int32_t width, int32_t height, int32_t stride,
                           uint32_t shm_format, int32_t buffer_scale) {
    if (!s || !data || width <= 0 || height <= 0 ||
        width > SWM_MAX_BUFFER_DIM || height > SWM_MAX_BUFFER_DIM ||
        stride <= 0 || (stride & 3) != 0 || (uint64_t)stride < (uint64_t)width * 4ULL) {
        return;
    }
    if (buffer_scale < 1) buffer_scale = 1;
    if (buffer_scale > 16) buffer_scale = 16;

    double out_scale = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int mul = (int)llround(out_scale / (double)buffer_scale);
    if (mul < 1) mul = 1;
    if (mul > 3) mul = 3;

    memset(s->cursor_pixels, 0, sizeof(s->cursor_pixels));
    bool opaque = (shm_format == WL_SHM_FORMAT_XRGB8888);
    const uint8_t *src_bytes = (const uint8_t *)data;

    int max_sy = height;
    int max_sx = width;
    if (max_sy * mul > SWM_CURSOR_SIZE) max_sy = SWM_CURSOR_SIZE / mul;
    if (max_sx * mul > SWM_CURSOR_SIZE) max_sx = SWM_CURSOR_SIZE / mul;

    for (int y = 0; y < max_sy; y++) {
        const uint32_t *row = (const uint32_t *)(src_bytes + (size_t)y * (size_t)stride);
        for (int x = 0; x < max_sx; x++) {
            uint32_t px = row[x];
            if (opaque) px |= 0xFF000000u;
            for (int dy = 0; dy < mul; dy++) {
                int dst_y = y * mul + dy;
                for (int dx = 0; dx < mul; dx++) {
                    int dst_x = x * mul + dx;
                    s->cursor_pixels[dst_y * SWM_CURSOR_SIZE + dst_x] = px;
                }
            }
        }
    }

    cursor_compute_phys_hotspot(s, buffer_scale, mul);

    notify_cursor_changed(s);
}

void swm_cursor_set_surface(struct swm_server *s, struct swm_surface *surf,
                            int32_t hotspot_x, int32_t hotspot_y) {
    if (!s) return;
    if (!surf) {
        swm_cursor_hide(s);
        return;
    }

    if (s->cursor_mode == SWM_CURSOR_SURFACE &&
        s->cursor_surface == surf &&
        s->cursor_hotspot_x == hotspot_x &&
        s->cursor_hotspot_y == hotspot_y) {
        return;
    }

    bool same_surface = (s->cursor_mode == SWM_CURSOR_SURFACE && s->cursor_surface == surf);
    s->cursor_mode = SWM_CURSOR_SURFACE;
    s->cursor_surface = surf;
    s->cursor_hotspot_x = hotspot_x;
    s->cursor_hotspot_y = hotspot_y;

    if (same_surface && surf->has_buffer) {
        int32_t bscale = surf->buffer_scale;
        if (bscale < 1) bscale = 1;
        if (bscale > 16) bscale = 16;
        double out_scale = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
        int mul = (int)llround(out_scale / (double)bscale);
        if (mul < 1) mul = 1;
        if (mul > 3) mul = 3;
        cursor_compute_phys_hotspot(s, bscale, mul);
        notify_cursor_changed(s);
        return;
    }

    /* If the client already committed an SHM buffer on this surface, apply it now */
    if (surf->current_buffer) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->current_buffer);
        if (shm) {
            wl_shm_buffer_begin_access(shm);
            int32_t w = wl_shm_buffer_get_width(shm);
            int32_t h = wl_shm_buffer_get_height(shm);
            int32_t stride = wl_shm_buffer_get_stride(shm);
            uint32_t fmt = wl_shm_buffer_get_format(shm);
            void *data = wl_shm_buffer_get_data(shm);
            if ((fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888) &&
                w > 0 && h > 0 && w <= SWM_MAX_BUFFER_DIM && h <= SWM_MAX_BUFFER_DIM &&
                stride > 0 && (stride & 3) == 0 && (uint64_t)stride >= (uint64_t)w * 4ULL && data) {
                swm_cursor_upload_shm(s, data, w, h, stride, fmt, surf->buffer_scale);
            }
            wl_shm_buffer_end_access(shm);
        }
    }
}

void swm_cursor_on_scale_change(struct swm_server *s) {
    if (!s || s->cursor_mode == SWM_CURSOR_HIDDEN) return;
    if (s->cursor_mode == SWM_CURSOR_SHAPE) {
        swm_cursor_rasterize_shape(s->cursor_shape, cursor_int_scale(s),
                                   s->cursor_pixels,
                                   &s->cursor_phys_hot_x, &s->cursor_phys_hot_y);
        notify_cursor_changed(s);
    } else if (s->cursor_mode == SWM_CURSOR_SURFACE && s->cursor_surface) {
        struct swm_surface *surf = s->cursor_surface;
        if (surf->current_buffer) {
            struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->current_buffer);
            if (shm) {
                wl_shm_buffer_begin_access(shm);
                int32_t w = wl_shm_buffer_get_width(shm);
                int32_t h = wl_shm_buffer_get_height(shm);
                int32_t stride = wl_shm_buffer_get_stride(shm);
                uint32_t fmt = wl_shm_buffer_get_format(shm);
                void *data = wl_shm_buffer_get_data(shm);
                if ((fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888) &&
                    w > 0 && h > 0 && w <= SWM_MAX_BUFFER_DIM && h <= SWM_MAX_BUFFER_DIM &&
                    stride > 0 && (stride & 3) == 0 && (uint64_t)stride >= (uint64_t)w * 4ULL && data) {
                    swm_cursor_upload_shm(s, data, w, h, stride, fmt, surf->buffer_scale);
                }
                wl_shm_buffer_end_access(shm);
                return;
            }
        }
        int32_t bscale = surf->buffer_scale;
        if (bscale < 1) bscale = 1;
        if (bscale > 16) bscale = 16;
        double out_scale = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
        int mul = (int)llround(out_scale / (double)bscale);
        if (mul < 1) mul = 1;
        if (mul > 3) mul = 3;
        cursor_compute_phys_hotspot(s, bscale, mul);
        notify_cursor_changed(s);
    }
}
