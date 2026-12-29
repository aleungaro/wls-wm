#define _GNU_SOURCE
#include "server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libdrm/drm_mode.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SWM_MAX_IPC_CLIENTS  32
#define SWM_IPC_BUF_CAP      4096
#define SWM_IPC_STATE_CAP    8192
#define SWM_IPC_OUT_INIT_CAP 8192
#define SWM_IPC_OUT_CAP      65536

struct swm_ipc_client {
    struct swm_ipc *ipc;
    int fd;
    struct wl_event_source *ev;
    bool subscribed;
    char in_buf[SWM_IPC_BUF_CAP];
    size_t in_len;
    char *out_buf;
    size_t out_cap;
    size_t out_head;
    size_t out_len;
    uint32_t ev_mask;
};

struct swm_ipc {
    struct swm_server *server;
    int listen_fd;
    struct wl_event_source *listen_ev;
    struct wl_event_source *idle_ev;
    char socket_path[108]; /* Matches sun_path limit */
    swm_ipc_action_fn on_action;

    bool dirty;
    char last_state[SWM_IPC_STATE_CAP];
    struct swm_ipc_client *clients[SWM_MAX_IPC_CLIENTS];
};

/* ---------- Safe Zero-Dep JSON Builder ---------- */

struct json_buf {
    char *data;
    size_t cap;
    size_t len;
};

static void jb_append(struct json_buf *jb, const char *s) {
    if (!s || jb->len + 1 >= jb->cap) return;
    while (*s && jb->len + 1 < jb->cap) {
        jb->data[jb->len++] = *s++;
    }
    jb->data[jb->len] = '\0';
}

static void jb_append_int(struct json_buf *jb, int v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%d", v);
    jb_append(jb, tmp);
}

static void jb_append_u32(struct json_buf *jb, uint32_t v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%u", v);
    jb_append(jb, tmp);
}

static void jb_append_u64(struct json_buf *jb, uint64_t v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
    jb_append(jb, tmp);
}

static void jb_append_double2(struct json_buf *jb, double v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%.2f", v);
    jb_append(jb, tmp);
}

static void jb_append_bool(struct json_buf *jb, bool b) {
    jb_append(jb, b ? "true" : "false");
}

#define SWM_IPC_MAX_STR_BYTES 256

static void jb_append_str(struct json_buf *jb, const char *s) {
    jb_append(jb, "\"");
    if (s) {
        size_t emitted = 0;
        const unsigned char *p = (const unsigned char *)s;
        while (*p && emitted < SWM_IPC_MAX_STR_BYTES && jb->len + 7 < jb->cap) {
            unsigned char c = *p;
            if (c < 0x80u) {
                if (c == '"')       jb_append(jb, "\\\"");
                else if (c == '\\') jb_append(jb, "\\\\");
                else if (c == '\b') jb_append(jb, "\\b");
                else if (c == '\f') jb_append(jb, "\\f");
                else if (c == '\n') jb_append(jb, "\\n");
                else if (c == '\r') jb_append(jb, "\\r");
                else if (c == '\t') jb_append(jb, "\\t");
                else if (c < 0x20u) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                    jb_append(jb, esc);
                } else {
                    jb->data[jb->len++] = (char)c;
                    jb->data[jb->len] = '\0';
                }
                p++;
                emitted++;
            } else {
                size_t clen = 1;
                if ((c & 0xE0u) == 0xC0u)      clen = 2;
                else if ((c & 0xF0u) == 0xE0u) clen = 3;
                else if ((c & 0xF8u) == 0xF0u) clen = 4;
                bool valid = (clen > 1);
                for (size_t k = 1; valid && k < clen; k++) {
                    if ((p[k] & 0xC0u) != 0x80u) valid = false;
                }
                if (!valid) {
                    p++;
                    continue;
                }
                if (emitted + clen > SWM_IPC_MAX_STR_BYTES ||
                    jb->len + clen + 2 >= jb->cap) {
                    break;
                }
                for (size_t k = 0; k < clen; k++) {
                    jb->data[jb->len++] = (char)p[k];
                }
                jb->data[jb->len] = '\0';
                p += clen;
                emitted += clen;
            }
        }
    }
    jb_append(jb, "\"");
}

static int column_index_of(const struct swm_workspace *ws, const struct swm_column *target) {
    if (!ws || !target) return -1;
    int idx = 0;
    const struct swm_column *col;
    wl_list_for_each(col, &ws->columns, link) {
        if (col == target) return idx;
        idx++;
    }
    return -1;
}

static void format_short_kb_layout(const struct swm_server *s, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!s) return;

    if (s->config.xkb_layout && s->config.xkb_layout[0] != '\0') {
        const char *p = s->config.xkb_layout;
        uint32_t target = s->mods_group;
        uint32_t cur = 0;
        const char *seg_start = p;
        const char *seg_end = NULL;
        while (*p) {
            if (*p == ',') {
                if (cur == target) {
                    seg_end = p;
                    break;
                }
                cur++;
                seg_start = p + 1;
            }
            p++;
        }
        if (!seg_end) {
            if (cur == target) {
                seg_end = p;
            } else {
                /* Group index out of range: fall back to first configured layout */
                seg_start = s->config.xkb_layout;
                const char *comma = strchr(seg_start, ',');
                seg_end = comma ? comma : (seg_start + strlen(seg_start));
            }
        }
        while (seg_start < seg_end && isspace((unsigned char)*seg_start)) seg_start++;
        while (seg_end > seg_start && isspace((unsigned char)*(seg_end - 1))) seg_end--;
        size_t n = (size_t)(seg_end - seg_start);
        if (n >= cap) n = cap - 1;
        memcpy(out, seg_start, n);
        out[n] = '\0';
        return;
    }

    if (s->xkb_keymap) {
        xkb_layout_index_t num = xkb_keymap_num_layouts(s->xkb_keymap);
        if (num > 0) {
            xkb_layout_index_t grp = s->mods_group < num ? s->mods_group : 0;
            const char *name = xkb_keymap_layout_get_name(s->xkb_keymap, grp);
            if (name && name[0] != '\0') {
                snprintf(out, cap, "%s", name);
            }
        }
    }
}

size_t swm_drm_format_connector_name(uint32_t connector_type, uint32_t connector_type_id,
                                     char *buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    const char *type_str = "Unknown";
    switch (connector_type) {
    case DRM_MODE_CONNECTOR_VGA:         type_str = "VGA"; break;
    case DRM_MODE_CONNECTOR_DVII:        type_str = "DVI-I"; break;
    case DRM_MODE_CONNECTOR_DVID:        type_str = "DVI-D"; break;
    case DRM_MODE_CONNECTOR_DVIA:        type_str = "DVI-A"; break;
    case DRM_MODE_CONNECTOR_Composite:   type_str = "Composite"; break;
    case DRM_MODE_CONNECTOR_SVIDEO:      type_str = "SVIDEO"; break;
    case DRM_MODE_CONNECTOR_LVDS:        type_str = "LVDS"; break;
    case DRM_MODE_CONNECTOR_Component:   type_str = "Component"; break;
    case DRM_MODE_CONNECTOR_9PinDIN:     type_str = "DIN"; break;
    case DRM_MODE_CONNECTOR_DisplayPort: type_str = "DP"; break;
    case DRM_MODE_CONNECTOR_HDMIA:       type_str = "HDMI-A"; break;
    case DRM_MODE_CONNECTOR_HDMIB:       type_str = "HDMI-B"; break;
    case DRM_MODE_CONNECTOR_TV:          type_str = "TV"; break;
    case DRM_MODE_CONNECTOR_eDP:         type_str = "eDP"; break;
    case DRM_MODE_CONNECTOR_VIRTUAL:     type_str = "Virtual"; break;
    case DRM_MODE_CONNECTOR_DSI:         type_str = "DSI"; break;
    case DRM_MODE_CONNECTOR_DPI:         type_str = "DPI"; break;
    case DRM_MODE_CONNECTOR_WRITEBACK:   type_str = "Writeback"; break;
    case DRM_MODE_CONNECTOR_SPI:         type_str = "SPI"; break;
    case DRM_MODE_CONNECTOR_USB:         type_str = "USB"; break;
    default:                             type_str = "Unknown"; break;
    }
    int n = snprintf(buf, cap, "%s-%u", type_str, connector_type_id);
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return (size_t)n < cap ? (size_t)n : (cap - 1);
}

void swm_output_scale_remember(struct swm_server *s, const char *name, double scale) {
    if (!s || !name || name[0] == '\0' || !isfinite(scale)) return;
    if (scale < 0.5) scale = 0.5;
    if (scale > 4.0) scale = 4.0;

    for (int i = 0; i < s->output_scale_count; i++) {
        if (strcmp(s->output_scales[i].name, name) == 0) {
            s->output_scales[i].scale = scale;
            return;
        }
    }
    if (s->output_scale_count < SWM_MAX_OUTPUT_SCALES) {
        struct swm_output_scale_entry *e = &s->output_scales[s->output_scale_count++];
        snprintf(e->name, sizeof(e->name), "%s", name);
        e->scale = scale;
    } else {
        /* Evict oldest entry */
        memmove(&s->output_scales[0], &s->output_scales[1],
                (SWM_MAX_OUTPUT_SCALES - 1) * sizeof(s->output_scales[0]));
        struct swm_output_scale_entry *e = &s->output_scales[SWM_MAX_OUTPUT_SCALES - 1];
        snprintf(e->name, sizeof(e->name), "%s", name);
        e->scale = scale;
    }
}

bool swm_output_scale_lookup(const struct swm_server *s, const char *name, double *out_scale) {
    if (!s || !name || name[0] == '\0') return false;
    for (int i = 0; i < s->output_scale_count; i++) {
        if (strcmp(s->output_scales[i].name, name) == 0) {
            if (out_scale) *out_scale = s->output_scales[i].scale;
            return true;
        }
    }
    return false;
}

static bool workspace_any_urgent(const struct swm_layout *l, const struct swm_workspace *ws) {
    if (!ws) return false;
    const struct swm_column *col;
    wl_list_for_each(col, &ws->columns, link) {
        const struct swm_view *v;
        wl_list_for_each(v, &col->views, link) {
            if (v->mapped && v->urgent) return true;
        }
    }
    if (l) {
        const struct swm_view *fv;
        wl_list_for_each(fv, &l->floating_views, link) {
            if (fv->mapped && fv->urgent && (fv->sticky || fv->float_ws == ws)) {
                return true;
            }
        }
    }
    return false;
}

static bool any_mapped_view_urgent(const struct swm_layout *l) {
    if (!l) return false;
    const struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        if (workspace_any_urgent(l, ws)) return true;
    }
    const struct swm_view *fv;
    wl_list_for_each(fv, &l->floating_views, link) {
        if (fv->mapped && fv->urgent) return true;
    }
    return false;
}

size_t swm_ipc_format_state(const struct swm_server *s, char *buf, size_t cap) {
    if (!s || !buf || cap < 4) return 0;
    buf[0] = '\0';
    /* Reserve space for closing tokens ("]}\n\0" and ",\"outputs\":[]}\n\0") so state JSON
     * never truncates mid-object even with many workspaces/outputs or small buffers. */
    const size_t out_tail_res = 4u;    /* "]}\n\0" */
    const size_t ws_tail_res  = 18u;   /* "],\"outputs\":[]}\n\0" */
    struct json_buf jb = {
        .data = buf,
        .cap = cap > ws_tail_res ? (cap - ws_tail_res + 1u) : (cap - 1u),
        .len = 0
    };

    const struct swm_layout *l = &s->layout;
    double sc = l->scale > 0.0 ? l->scale : 1.0;
    int out_w = (int)(l->viewport_w * sc + 0.5);
    int out_h = (int)(l->viewport_h * sc + 0.5);
    int hz = s->config.output_hz > 0 ? s->config.output_hz : 60;
    bool is_drm = (s->backend && s->backend->is_drm);
    const struct swm_view *foc = swm_layout_focused_view(l);
    const struct swm_view *fs = swm_layout_fullscreen_view(l);
    const char *out_name = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
        ? s->backend->ops->get_output_name(s->backend) : NULL;
    if (!out_name || out_name[0] == '\0') {
        out_name = is_drm ? "drm-0" : "nested";
    }

    jb_append(&jb, "{\"type\":\"state\",\"output\":{\"name\":");
    jb_append_str(&jb, out_name);
    jb_append(&jb, ",\"width\":");
    jb_append_int(&jb, out_w);
    jb_append(&jb, ",\"height\":");
    jb_append_int(&jb, out_h);
    jb_append(&jb, ",\"scale\":");
    jb_append_double2(&jb, sc);
    jb_append(&jb, ",\"hz\":");
    jb_append_int(&jb, hz);
    jb_append(&jb, ",\"drm\":");
    jb_append_bool(&jb, is_drm);
    jb_append(&jb, "},\"output_name\":");
    jb_append_str(&jb, out_name);
    jb_append(&jb, ",\"scale\":");
    jb_append_double2(&jb, sc);
    jb_append(&jb, ",\"locked\":");
    jb_append_bool(&jb, s->session_lock_active);
    jb_append(&jb, ",\"overview\":");
    jb_append_bool(&jb, l->overview_active);
    jb_append(&jb, ",\"fullscreen\":");
    jb_append_bool(&jb, fs != NULL);
    jb_append(&jb, ",\"workspace_index\":");
    jb_append_int(&jb, l->active_ws ? l->active_ws->index : 0);
    jb_append(&jb, ",\"workspace_count\":");
    jb_append_int(&jb, l->workspace_count);
    jb_append(&jb, ",\"scratchpad_count\":");
    jb_append_int(&jb, l->scratchpad_count);
    char kb_layout[32];
    format_short_kb_layout(s, kb_layout, sizeof(kb_layout));
    jb_append(&jb, ",\"kb_layout\":");
    jb_append_str(&jb, kb_layout);
    jb_append(&jb, ",\"urgent\":");
    jb_append_bool(&jb, any_mapped_view_urgent(l));

    if (foc) {
        bool is_max = foc->floating
            ? foc->float_maximized
            : (foc->column && foc->column->maximized);
        int col_idx = (foc->column && foc->column->ws)
            ? column_index_of(foc->column->ws, foc->column) : -1;

        jb_append(&jb, ",\"focused\":{\"id\":");
        jb_append_int(&jb, (int)foc->id);
        jb_append(&jb, ",\"floating\":");
        jb_append_bool(&jb, foc->floating);
        jb_append(&jb, ",\"sticky\":");
        jb_append_bool(&jb, foc->sticky);
        jb_append(&jb, ",\"fullscreen\":");
        jb_append_bool(&jb, foc->fullscreen);
        jb_append(&jb, ",\"maximized\":");
        jb_append_bool(&jb, is_max);
        jb_append(&jb, ",\"column\":");
        jb_append_int(&jb, col_idx);
        jb_append(&jb, ",\"app_id\":");
        jb_append_str(&jb, foc->app_id ? foc->app_id : "");
        jb_append(&jb, ",\"title\":");
        jb_append_str(&jb, foc->title ? foc->title : "");
        jb_append(&jb, "}");
    } else {
        jb_append(&jb, ",\"focused\":null");
    }

    jb_append(&jb, ",\"workspaces\":[");
    bool first = true;
    const struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        char entry[256];
        struct json_buf eb = { .data = entry, .cap = sizeof(entry), .len = 0 };
        entry[0] = '\0';
        int fcol = (ws->focused && ws->focused->column)
            ? column_index_of(ws, ws->focused->column) : -1;
        jb_append(&eb, "{\"index\":");
        jb_append_int(&eb, ws->index);
        jb_append(&eb, ",\"active\":");
        jb_append_bool(&eb, ws == l->active_ws);
        jb_append(&eb, ",\"columns\":");
        jb_append_int(&eb, ws->column_count);
        jb_append(&eb, ",\"focused_column\":");
        jb_append_int(&eb, fcol);
        jb_append(&eb, ",\"urgent\":");
        jb_append_bool(&eb, workspace_any_urgent(l, ws));
        jb_append(&eb, "}");

        size_t need = eb.len + (first ? 0u : 1u);
        if (jb.len + need + ws_tail_res > cap) break;
        if (!first) jb_append(&jb, ",");
        first = false;
        jb_append(&jb, entry);
    }

    jb.cap = cap > out_tail_res ? (cap - out_tail_res + 1u) : cap;
    jb_append(&jb, "],\"outputs\":[");
    int emitted_outputs = 0;
    int active_out_idx = s->active_output_idx;
    if (active_out_idx < 0 || active_out_idx >= s->output_head_count ||
        !s->output_heads[active_out_idx].enabled) {
        active_out_idx = -1;
        for (int i = 0; i < s->output_head_count; i++) {
            if (s->output_heads[i].enabled) {
                active_out_idx = i;
                break;
            }
        }
    }
    for (int i = 0; i < s->output_head_count; i++) {
        const struct swm_output_head *h = &s->output_heads[i];
        if (!h->enabled) continue;
        int hw = out_w;
        int hh = out_h;
        if (h->current_mode_idx >= 0 && h->current_mode_idx < h->mode_count) {
            hw = h->modes[h->current_mode_idx].width;
            hh = h->modes[h->current_mode_idx].height;
        }
        double hsc = h->scale > 0.0 ? h->scale : sc;
        bool is_active = (i == active_out_idx);
        int hws = (is_active && l->active_ws) ? l->active_ws->index : h->active_workspace;
        if (hws < 0) hws = 0;

        char entry[256];
        struct json_buf eb = { .data = entry, .cap = sizeof(entry), .len = 0 };
        entry[0] = '\0';
        jb_append(&eb, "{\"name\":");
        jb_append_str(&eb, h->name);
        jb_append(&eb, ",\"active\":");
        jb_append_bool(&eb, is_active);
        jb_append(&eb, ",\"active_workspace\":");
        jb_append_int(&eb, hws);
        jb_append(&eb, ",\"scale\":");
        jb_append_double2(&eb, hsc);
        jb_append(&eb, ",\"width\":");
        jb_append_int(&eb, hw);
        jb_append(&eb, ",\"height\":");
        jb_append_int(&eb, hh);
        jb_append(&eb, ",\"x\":");
        jb_append_int(&eb, h->x);
        jb_append(&eb, ",\"y\":");
        jb_append_int(&eb, h->y);
        jb_append(&eb, "}");

        size_t need = eb.len + (emitted_outputs > 0 ? 1u : 0u);
        if (jb.len + need + out_tail_res > cap) break;
        if (emitted_outputs > 0) jb_append(&jb, ",");
        jb_append(&jb, entry);
        emitted_outputs++;
    }
    if (emitted_outputs == 0) {
        char entry[256];
        struct json_buf eb = { .data = entry, .cap = sizeof(entry), .len = 0 };
        entry[0] = '\0';
        jb_append(&eb, "{\"name\":");
        jb_append_str(&eb, out_name);
        jb_append(&eb, ",\"active\":true,\"active_workspace\":");
        jb_append_int(&eb, l->active_ws ? l->active_ws->index : 0);
        jb_append(&eb, ",\"scale\":");
        jb_append_double2(&eb, sc);
        jb_append(&eb, ",\"width\":");
        jb_append_int(&eb, out_w);
        jb_append(&eb, ",\"height\":");
        jb_append_int(&eb, out_h);
        jb_append(&eb, ",\"x\":0,\"y\":0}");
        if (jb.len + eb.len + out_tail_res <= cap) {
            jb_append(&jb, entry);
        }
    }
    jb.cap = cap;
    jb_append(&jb, "]}\n");
    return jb.len;
}

static void format_window_entry(char *out, size_t cap, uint32_t id,
                                int ws_idx, int col_idx,
                                bool focused, bool floating, bool sticky, bool scratchpad,
                                bool maximized, bool urgent,
                                const char *app_id, const char *title) {
    out[0] = '\0';
    struct json_buf jb = { .data = out, .cap = cap, .len = 0 };
    jb_append(&jb, "{\"id\":");
    jb_append_u32(&jb, id);
    jb_append(&jb, ",\"ws\":");
    jb_append_int(&jb, ws_idx);
    jb_append(&jb, ",\"col\":");
    jb_append_int(&jb, col_idx);
    jb_append(&jb, ",\"focused\":");
    jb_append_bool(&jb, focused);
    jb_append(&jb, ",\"floating\":");
    jb_append_bool(&jb, floating);
    jb_append(&jb, ",\"sticky\":");
    jb_append_bool(&jb, sticky);
    jb_append(&jb, ",\"scratchpad\":");
    jb_append_bool(&jb, scratchpad);
    jb_append(&jb, ",\"maximized\":");
    jb_append_bool(&jb, maximized);
    jb_append(&jb, ",\"urgent\":");
    jb_append_bool(&jb, urgent);
    jb_append(&jb, ",\"app_id\":");
    jb_append_str(&jb, app_id ? app_id : "");
    jb_append(&jb, ",\"title\":");
    jb_append_str(&jb, title ? title : "");
    jb_append(&jb, "}");
}

size_t swm_ipc_format_windows(const struct swm_server *s, char *buf, size_t cap) {
    if (!s || !buf || cap < 4) return 0;
    buf[0] = '\0';
    /* Reserve 3 bytes for "]\n\0" so output is always valid terminated JSON */
    struct json_buf jb = { .data = buf, .cap = cap - 2, .len = 0 };
    jb_append(&jb, "[");

    const struct swm_layout *l = &s->layout;
    const struct swm_view *foc = swm_layout_focused_view(l);
    bool first = true;
    char entry[1024];

    const struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        int col_idx = 0;
        const struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            const struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (!v->mapped) continue;
                format_window_entry(entry, sizeof(entry), v->id, ws->index, col_idx,
                                    v == foc, false, v->sticky, v->in_scratchpad,
                                    col->maximized, v->urgent,
                                    v->app_id, v->title);
                size_t elen = strlen(entry);
                size_t need = elen + (first ? 0u : 1u);
                if (jb.len + need >= jb.cap) goto done;
                if (!first) jb_append(&jb, ",");
                first = false;
                jb_append(&jb, entry);
            }
            col_idx++;
        }
    }

    const struct swm_view *fv;
    wl_list_for_each(fv, &l->floating_views, link) {
        if (!fv->mapped) continue;
        int ws_idx = fv->sticky ? -1 : (fv->float_ws ? fv->float_ws->index : 0);
        format_window_entry(entry, sizeof(entry), fv->id, ws_idx, -1,
                            fv == foc, true, fv->sticky, fv->in_scratchpad,
                            fv->float_maximized, fv->urgent,
                            fv->app_id, fv->title);
        size_t elen = strlen(entry);
        size_t need = elen + (first ? 0u : 1u);
        if (jb.len + need >= jb.cap) goto done;
        if (!first) jb_append(&jb, ",");
        first = false;
        jb_append(&jb, entry);
    }

done:
    jb.cap = cap;
    jb_append(&jb, "]\n");
    return jb.len;
}

size_t swm_ipc_format_diagnostics(const struct swm_server *s, char *buf, size_t cap) {
    if (!s || !buf || cap < 4) return 0;
    buf[0] = '\0';
    struct json_buf jb = { .data = buf, .cap = cap - 1, .len = 0 };

    int client_count = 0;
    if (s->display) {
        struct wl_list *clist = wl_display_get_client_list(s->display);
        if (clist) {
            struct wl_client *cl;
            wl_client_for_each(cl, clist) {
                (void)cl;
                client_count++;
            }
        }
    }

    int view_count = 0;
    const struct swm_layout *l = &s->layout;
    if (l->workspaces.next != NULL) {
        const struct swm_workspace *ws;
        wl_list_for_each(ws, &l->workspaces, link) {
            const struct swm_column *col;
            wl_list_for_each(col, &ws->columns, link) {
                const struct swm_view *v;
                wl_list_for_each(v, &col->views, link) {
                    if (v->mapped) view_count++;
                }
            }
        }
    }
    if (l->floating_views.next != NULL) {
        const struct swm_view *fv;
        wl_list_for_each(fv, &l->floating_views, link) {
            if (fv->mapped) view_count++;
        }
    }

    bool atomic_kms = (s->backend && s->backend->ops && s->backend->ops->is_atomic_kms)
        ? s->backend->ops->is_atomic_kms(s->backend) : false;
    const char *drm_conn = (s->backend && s->backend->is_drm &&
                            s->backend->ops && s->backend->ops->get_output_name)
        ? s->backend->ops->get_output_name(s->backend) : NULL;
    if (!drm_conn) drm_conn = "";

    uint64_t now = swm_now_ns();
    uint64_t uptime_ms = (s->start_time_ns > 0 && now >= s->start_time_ns)
        ? ((now - s->start_time_ns) / 1000000ULL) : 0ULL;

    jb_append(&jb, "{\"ok\":true,\"vulkan_device_lost\":");
    jb_append_u64(&jb, s->diag_vk_device_lost);
    jb_append(&jb, ",\"flip_timeouts\":");
    jb_append_u64(&jb, s->diag_flip_timeouts);
    jb_append(&jb, ",\"atomic_kms\":");
    jb_append_bool(&jb, atomic_kms);
    jb_append(&jb, ",\"drm_connector\":");
    jb_append_str(&jb, drm_conn);
    jb_append(&jb, ",\"clients\":");
    jb_append_int(&jb, client_count);
    jb_append(&jb, ",\"views\":");
    jb_append_int(&jb, view_count);
    jb_append(&jb, ",\"uptime_ms\":");
    jb_append_u64(&jb, uptime_ms);
    jb_append(&jb, ",\"locked\":");
    jb_append_bool(&jb, s->session_lock_active);
    jb_append(&jb, "}\n");
    return jb.len;
}

/* ---------- Client Transport ---------- */

static void ipc_close_client(struct swm_ipc_client *c) {
    if (!c) return;
    struct swm_ipc *ipc = c->ipc;
    for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
        if (ipc->clients[i] == c) {
            ipc->clients[i] = NULL;
            break;
        }
    }
    if (c->ev) wl_event_source_remove(c->ev);
    if (c->fd >= 0) close(c->fd);
    free(c->out_buf);
    free(c);
}

static void ipc_update_ev_mask(struct swm_ipc_client *c) {
    if (!c || !c->ev) return;
    uint32_t want = WL_EVENT_READABLE | (c->out_len > 0 ? WL_EVENT_WRITABLE : 0u);
    if (want != c->ev_mask) {
        c->ev_mask = want;
        wl_event_source_fd_update(c->ev, want);
    }
}

static bool ipc_flush_out(struct swm_ipc_client *c) {
    if (!c || c->fd < 0) return false;
    while (c->out_len > 0) {
        ssize_t n = send(c->fd, c->out_buf + c->out_head, c->out_len,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            c->out_head += (size_t)n;
            c->out_len -= (size_t)n;
            if (c->out_len == 0) {
                c->out_head = 0;
            }
            continue;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return false;
        }
        return false;
    }
    ipc_update_ev_mask(c);
    return true;
}

static bool ipc_send_raw(struct swm_ipc_client *c, const char *data, size_t len) {
    if (!c || c->fd < 0) return false;
    if (len == 0) return true;

    const char *rem_data = data;
    size_t rem_len = len;

    /* Fast path: try immediate non-blocking write when queue is empty */
    if (c->out_len == 0) {
        for (;;) {
            ssize_t n = send(c->fd, rem_data, rem_len, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n == (ssize_t)rem_len) {
                return true;
            }
            if (n > 0) {
                rem_data += n;
                rem_len -= (size_t)n;
                break; /* Queue remaining bytes */
            }
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return false;
            }
            return false;
        }
    }

    if (c->out_len + rem_len > SWM_IPC_OUT_CAP) {
        swm_log(SWM_LOG_WARN, "ipc",
                "client write buffer overflow (%zu + %zu > %d); disconnecting",
                c->out_len, rem_len, SWM_IPC_OUT_CAP);
        return false;
    }

    /* Compact queued bytes to start of buffer if needed */
    if (c->out_head > 0 && c->out_head + c->out_len + rem_len > c->out_cap) {
        if (c->out_len > 0) {
            memmove(c->out_buf, c->out_buf + c->out_head, c->out_len);
        }
        c->out_head = 0;
    }

    if (c->out_head + c->out_len + rem_len > c->out_cap) {
        size_t new_cap = c->out_cap ? c->out_cap : SWM_IPC_OUT_INIT_CAP;
        while (new_cap < c->out_len + rem_len) {
            new_cap *= 2;
        }
        if (new_cap > SWM_IPC_OUT_CAP) new_cap = SWM_IPC_OUT_CAP;
        char *nb = realloc(c->out_buf, new_cap);
        if (!nb) return false;
        c->out_buf = nb;
        c->out_cap = new_cap;
    }

    memcpy(c->out_buf + c->out_head + c->out_len, rem_data, rem_len);
    c->out_len += rem_len;
    ipc_update_ev_mask(c);
    return true;
}

static void ipc_handle_line(struct swm_ipc_client *c, char *line) {
    struct swm_ipc *ipc = c->ipc;
    while (*line && isspace((unsigned char)*line)) line++;
    size_t len = strlen(line);
    while (len > 0 && isspace((unsigned char)line[len - 1])) {
        line[--len] = '\0';
    }
    if (len == 0) return;

    if (strcmp(line, "get-state") == 0) {
        char state[SWM_IPC_STATE_CAP];
        size_t slen = swm_ipc_format_state(ipc->server, state, sizeof(state));
        if (!ipc_send_raw(c, state, slen)) {
            ipc_close_client(c);
        }
        return;
    }

    if (strcmp(line, "get-windows") == 0) {
        char wins[32768];
        size_t wlen = swm_ipc_format_windows(ipc->server, wins, sizeof(wins));
        if (!ipc_send_raw(c, wins, wlen)) {
            ipc_close_client(c);
        }
        return;
    }

    if (strcmp(line, "get-diagnostics") == 0) {
        char diag[1024];
        size_t dlen = swm_ipc_format_diagnostics(ipc->server, diag, sizeof(diag));
        if (!ipc_send_raw(c, diag, dlen)) {
            ipc_close_client(c);
        }
        return;
    }

    if (strcmp(line, "subscribe") == 0) {
        c->subscribed = true;
        char state[SWM_IPC_STATE_CAP];
        size_t slen = swm_ipc_format_state(ipc->server, state, sizeof(state));
        if (!ipc_send_raw(c, state, slen)) {
            ipc_close_client(c);
        }
        return;
    }

    if (strncmp(line, "action ", 7) == 0) {
        char *act = line + 7;
        while (*act && isspace((unsigned char)*act)) act++;
        char *arg = NULL;
        char *sp = act;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        if (*sp) {
            *sp = '\0';
            arg = sp + 1;
            while (*arg && isspace((unsigned char)*arg)) arg++;
            if (*arg == '\0') arg = NULL;
        }

        bool ok = false;
        if (ipc->on_action && *act != '\0') {
            ok = ipc->on_action(ipc->server, act, arg);
        }
        const char *resp = ok ? "{\"ok\":true}\n"
                              : "{\"ok\":false,\"error\":\"unknown or disallowed action\"}\n";
        if (!ipc_send_raw(c, resp, strlen(resp))) {
            ipc_close_client(c);
        }
        if (ok) {
            swm_ipc_mark_dirty(ipc->server);
        }
        return;
    }

    const char *err = "{\"ok\":false,\"error\":\"unknown command\"}\n";
    if (!ipc_send_raw(c, err, strlen(err))) {
        ipc_close_client(c);
    }
}

static int on_ipc_client_event(int fd, uint32_t mask, void *data) {
    struct swm_ipc_client *c = data;
    if (mask & WL_EVENT_ERROR) {
        ipc_close_client(c);
        return 0;
    }
    if (mask & WL_EVENT_WRITABLE) {
        if (!ipc_flush_out(c)) {
            ipc_close_client(c);
            return 0;
        }
    }
    if ((mask & WL_EVENT_HANGUP) && !(mask & WL_EVENT_READABLE)) {
        ipc_close_client(c);
        return 0;
    }
    if (!(mask & WL_EVENT_READABLE)) return 0;

    for (;;) {
        size_t avail = sizeof(c->in_buf) - 1 - c->in_len;
        if (avail == 0) {
            /* Oversized line without newline — disconnect misbehaving client */
            ipc_close_client(c);
            return 0;
        }
        ssize_t n = recv(fd, c->in_buf + c->in_len, avail, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            ipc_close_client(c);
            return 0;
        }
        if (n == 0) {
            ipc_close_client(c);
            return 0;
        }
        c->in_len += (size_t)n;
        c->in_buf[c->in_len] = '\0';

        char *nl;
        while ((nl = memchr(c->in_buf, '\n', c->in_len)) != NULL) {
            *nl = '\0';
            size_t consumed = (size_t)(nl - c->in_buf) + 1;
            char line_copy[SWM_IPC_BUF_CAP];
            snprintf(line_copy, sizeof(line_copy), "%s", c->in_buf);

            size_t rem = c->in_len - consumed;
            if (rem > 0) {
                memmove(c->in_buf, c->in_buf + consumed, rem);
            }
            c->in_len = rem;
            c->in_buf[c->in_len] = '\0';

            /* Client may close inside ipc_handle_line */
            struct swm_ipc *ipc = c->ipc;
            ipc_handle_line(c, line_copy);
            bool still_alive = false;
            for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
                if (ipc->clients[i] == c) {
                    still_alive = true;
                    break;
                }
            }
            if (!still_alive) return 0;
        }
    }
    return 0;
}

static int on_ipc_accept(int fd, uint32_t mask, void *data) {
    struct swm_ipc *ipc = data;
    (void)mask;

    for (;;) {
        int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            break;
        }

        /* Defense-in-depth: verify peer UID matches compositor effective UID */
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
            cred.uid != geteuid()) {
            close(cfd);
            continue;
        }

        int slot = -1;
        for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
            if (!ipc->clients[i]) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            close(cfd);
            continue;
        }

        struct swm_ipc_client *c = calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            continue;
        }
        c->ipc = ipc;
        c->fd = cfd;
        c->ev_mask = WL_EVENT_READABLE;
        c->ev = wl_event_loop_add_fd(ipc->server->loop, cfd, WL_EVENT_READABLE,
                                     on_ipc_client_event, c);
        if (!c->ev) {
            close(cfd);
            free(c);
            continue;
        }
        ipc->clients[slot] = c;
    }
    return 0;
}

static void on_ipc_idle_flush(void *data) {
    struct swm_ipc *ipc = data;
    ipc->idle_ev = NULL;
    swm_ipc_flush(ipc->server);
}

void swm_ipc_mark_dirty(struct swm_server *s) {
    if (!s || !s->ipc) return;
    s->ipc->dirty = true;
    if (s->loop && !s->ipc->idle_ev) {
        s->ipc->idle_ev = wl_event_loop_add_idle(s->loop, on_ipc_idle_flush, s->ipc);
    }
}

void swm_ipc_flush(struct swm_server *s) {
    if (!s || !s->ipc || !s->ipc->dirty) return;
    struct swm_ipc *ipc = s->ipc;
    ipc->dirty = false;

    bool any_sub = false;
    for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
        if (ipc->clients[i] && ipc->clients[i]->subscribed) {
            any_sub = true;
            break;
        }
    }
    if (!any_sub) return;

    char state[SWM_IPC_STATE_CAP];
    size_t slen = swm_ipc_format_state(s, state, sizeof(state));
    if (slen == 0 || strcmp(state, ipc->last_state) == 0) {
        return; /* Deduplicate identical state snapshots */
    }
    memcpy(ipc->last_state, state, slen + 1);

    for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
        struct swm_ipc_client *c = ipc->clients[i];
        if (c && c->subscribed) {
            if (!ipc_send_raw(c, state, slen)) {
                ipc_close_client(c);
            }
        }
    }
}

bool swm_ipc_init(struct swm_server *s, const char *override_path, swm_ipc_action_fn on_action) {
    if (!s || !s->loop) return false;

    struct swm_ipc *ipc = calloc(1, sizeof(*ipc));
    if (!ipc) return false;
    ipc->server = s;
    ipc->listen_fd = -1;
    ipc->on_action = on_action;

    if (override_path && override_path[0] != '\0') {
        snprintf(ipc->socket_path, sizeof(ipc->socket_path), "%s", override_path);
    } else {
        const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
        const char *wd = s->socket_name ? s->socket_name : "wls-wm";
        if (xdg_rt && xdg_rt[0] != '\0') {
            snprintf(ipc->socket_path, sizeof(ipc->socket_path),
                     "%s/wls-wm-%s.sock", xdg_rt, wd);
        } else {
            snprintf(ipc->socket_path, sizeof(ipc->socket_path),
                     "/tmp/wls-wm-%u-%s.sock", (unsigned)geteuid(), wd);
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        free(ipc);
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(ipc->socket_path) >= sizeof(addr.sun_path)) {
        close(fd);
        free(ipc);
        return false;
    }
    memcpy(addr.sun_path, ipc->socket_path, strlen(ipc->socket_path) + 1);

    unlink(ipc->socket_path);
    mode_t old_umask = umask(0077);
    int bret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_umask);
    if (bret < 0) {
        swm_log(SWM_LOG_ERROR, "ipc", "bind(%s) failed: %s", ipc->socket_path, strerror(errno));
        close(fd);
        free(ipc);
        return false;
    }
    chmod(ipc->socket_path, 0600);

    if (listen(fd, 16) < 0) {
        unlink(ipc->socket_path);
        close(fd);
        free(ipc);
        return false;
    }

    ipc->listen_fd = fd;
    ipc->listen_ev = wl_event_loop_add_fd(s->loop, fd, WL_EVENT_READABLE, on_ipc_accept, ipc);
    if (!ipc->listen_ev) {
        unlink(ipc->socket_path);
        close(fd);
        free(ipc);
        return false;
    }

    s->ipc = ipc;
    s->ipc_socket_path = ipc->socket_path;
    return true;
}

void swm_ipc_finish(struct swm_server *s) {
    if (!s || !s->ipc) return;
    struct swm_ipc *ipc = s->ipc;
    if (ipc->idle_ev) wl_event_source_remove(ipc->idle_ev);
    for (int i = 0; i < SWM_MAX_IPC_CLIENTS; i++) {
        if (ipc->clients[i]) ipc_close_client(ipc->clients[i]);
    }
    if (ipc->listen_ev) wl_event_source_remove(ipc->listen_ev);
    if (ipc->listen_fd >= 0) close(ipc->listen_fd);
    if (ipc->socket_path[0] != '\0') unlink(ipc->socket_path);
    free(ipc);
    s->ipc = NULL;
    s->ipc_socket_path = NULL;
}
