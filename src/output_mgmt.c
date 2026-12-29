#define _GNU_SOURCE
#include "server.h"
#include "wlr-output-management-unstable-v1-server-protocol.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

/* ---------- wlr-output-management-unstable-v1 (v4) ---------- */

struct om_mode_inst {
    struct wl_resource *resource;
    int head_idx;
    int mode_idx;
    struct wl_list link;
};

struct om_head_inst {
    struct wl_resource *resource;
    struct om_manager_client *mgr;
    int head_idx;
    struct wl_list modes; /* om_mode_inst */
    struct wl_list link;
};

struct om_manager_client {
    struct swm_server *server;
    struct wl_resource *resource;
    struct wl_list heads; /* om_head_inst */
    struct wl_list link;  /* server->output_managers */
};

struct om_config_head {
    struct om_config *cfg;
    struct wl_resource *resource;
    struct wl_resource *head_res;
    int head_idx;
    bool enabled;
    bool set_mode;
    bool set_custom_mode;
    bool set_position;
    bool set_transform;
    bool set_scale;
    bool set_adaptive_sync;

    int mode_idx;
    int32_t custom_w, custom_h, custom_refresh;
    int32_t x, y;
    int32_t transform;
    double scale;
    uint32_t adaptive_sync;
    struct wl_list link;
};

struct om_config {
    struct swm_server *server;
    struct wl_resource *resource;
    uint32_t serial;
    bool used;
    bool configured_mask[SWM_MAX_OUTPUT_HEADS];
    int head_count;
    struct wl_list heads; /* om_config_head */
};

static void ensure_default_head(struct swm_server *s) {
    if (!s || s->output_head_count > 0) return;
    struct swm_output_head *h = &s->output_heads[0];
    memset(h, 0, sizeof(*h));
    const char *name = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
        ? s->backend->ops->get_output_name(s->backend) : NULL;
    snprintf(h->name, sizeof(h->name), "%s", (name && name[0]) ? name : "WLS-1");
    snprintf(h->description, sizeof(h->description), "wls-wm virtual/primary output (%s)", h->name);
    snprintf(h->make, sizeof(h->make), "wls-wm");
    snprintf(h->model, sizeof(h->model), "%s", h->name);
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    int32_t pw = (int32_t)llround(s->layout.viewport_w * sc);
    int32_t ph = (int32_t)llround(s->layout.viewport_h * sc);
    if (pw <= 0) pw = 1920;
    if (ph <= 0) ph = 1080;
    int32_t hz_mhz = (s->config.output_hz > 0 ? s->config.output_hz : 60) * 1000;

    h->enabled = true;
    h->x = 0;
    h->y = 0;
    h->scale = sc;
    h->transform = WL_OUTPUT_TRANSFORM_NORMAL;
    h->adaptive_sync = (s->config.vrr_mode == SWM_VRR_ON);
    h->mode_count = 1;
    h->current_mode_idx = 0;
    h->modes[0].width = pw;
    h->modes[0].height = ph;
    h->modes[0].refresh_mhz = hz_mhz;
    h->modes[0].preferred = true;
    s->output_head_count = 1;
}

static void mode_release_req(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_output_mode_v1_interface om_mode_impl = {
    .release = mode_release_req,
};

static void mode_resource_destroy(struct wl_resource *r) {
    struct om_mode_inst *mi = wl_resource_get_user_data(r);
    if (!mi) return;
    wl_list_remove(&mi->link);
    free(mi);
}

static void head_release_req(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_output_head_v1_interface om_head_impl = {
    .release = head_release_req,
};

static void head_resource_destroy(struct wl_resource *r) {
    struct om_head_inst *hi = wl_resource_get_user_data(r);
    if (!hi) return;
    struct om_mode_inst *mi, *mtmp;
    wl_list_for_each_safe(mi, mtmp, &hi->modes, link) {
        wl_list_remove(&mi->link);
        wl_list_init(&mi->link);
        mi->head_idx = -1;
    }
    wl_list_remove(&hi->link);
    free(hi);
}

static void send_head_snapshot(struct om_manager_client *mc, int idx) {
    struct swm_server *s = mc->server;
    const struct swm_output_head *h = &s->output_heads[idx];
    uint32_t ver = (uint32_t)wl_resource_get_version(mc->resource);
    struct wl_client *client = wl_resource_get_client(mc->resource);

    struct wl_resource *hres = wl_resource_create(client, &zwlr_output_head_v1_interface,
                                                  (int)ver, 0);
    if (!hres) return;
    struct om_head_inst *hi = calloc(1, sizeof(*hi));
    if (!hi) {
        wl_resource_destroy(hres);
        return;
    }
    hi->resource = hres;
    hi->mgr = mc;
    hi->head_idx = idx;
    wl_list_init(&hi->modes);
    wl_list_insert(mc->heads.prev, &hi->link);
    wl_resource_set_implementation(hres, &om_head_impl, hi, head_resource_destroy);

    zwlr_output_manager_v1_send_head(mc->resource, hres);
    zwlr_output_head_v1_send_name(hres, h->name);
    zwlr_output_head_v1_send_description(hres, h->description[0] ? h->description : h->name);
    if (h->phys_w_mm > 0 && h->phys_h_mm > 0) {
        zwlr_output_head_v1_send_physical_size(hres, h->phys_w_mm, h->phys_h_mm);
    }
    if (ver >= 2) {
        if (h->make[0]) zwlr_output_head_v1_send_make(hres, h->make);
        if (h->model[0]) zwlr_output_head_v1_send_model(hres, h->model);
    }

    struct wl_resource *cur_mode_res = NULL;
    uint32_t mver = ver < 3 ? ver : 3;
    for (int m = 0; m < h->mode_count && m < SWM_MAX_HEAD_MODES; m++) {
        struct wl_resource *mres = wl_resource_create(client, &zwlr_output_mode_v1_interface,
                                                      (int)mver, 0);
        if (!mres) continue;
        struct om_mode_inst *mi = calloc(1, sizeof(*mi));
        if (!mi) {
            wl_resource_destroy(mres);
            continue;
        }
        mi->resource = mres;
        mi->head_idx = idx;
        mi->mode_idx = m;
        wl_list_insert(hi->modes.prev, &mi->link);
        wl_resource_set_implementation(mres, &om_mode_impl, mi, mode_resource_destroy);

        zwlr_output_head_v1_send_mode(hres, mres);
        zwlr_output_mode_v1_send_size(mres, h->modes[m].width, h->modes[m].height);
        if (h->modes[m].refresh_mhz > 0) {
            zwlr_output_mode_v1_send_refresh(mres, h->modes[m].refresh_mhz);
        }
        if (h->modes[m].preferred) {
            zwlr_output_mode_v1_send_preferred(mres);
        }
        if (m == h->current_mode_idx) {
            cur_mode_res = mres;
        }
    }

    zwlr_output_head_v1_send_enabled(hres, h->enabled ? 1 : 0);
    if (h->enabled) {
        if (cur_mode_res) {
            zwlr_output_head_v1_send_current_mode(hres, cur_mode_res);
        }
        zwlr_output_head_v1_send_position(hres, h->x, h->y);
        zwlr_output_head_v1_send_transform(hres, h->transform);
        zwlr_output_head_v1_send_scale(hres, wl_fixed_from_double(h->scale > 0.0 ? h->scale : 1.0));
        if (ver >= 4) {
            zwlr_output_head_v1_send_adaptive_sync(
                hres, h->adaptive_sync
                ? ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED
                : ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
        }
    }
}

static void clear_manager_heads(struct om_manager_client *mc) {
    struct om_head_inst *hi, *htmp;
    wl_list_for_each_safe(hi, htmp, &mc->heads, link) {
        struct om_mode_inst *mi, *mtmp;
        wl_list_for_each_safe(mi, mtmp, &hi->modes, link) {
            struct wl_resource *mres = mi->resource;
            zwlr_output_mode_v1_send_finished(mres);
            wl_list_remove(&mi->link);
            wl_list_init(&mi->link);
            mi->head_idx = -1;
            if (wl_resource_get_version(mres) < 3) {
                wl_resource_destroy(mres);
            }
        }
        struct wl_resource *hres = hi->resource;
        zwlr_output_head_v1_send_finished(hres);
        wl_list_remove(&hi->link);
        wl_list_init(&hi->link);
        hi->head_idx = -1;
        if (wl_resource_get_version(hres) < 3) {
            wl_resource_destroy(hres);
        }
    }
}

void swm_output_mgmt_notify_all(struct swm_server *s) {
    if (!s) return;
    ensure_default_head(s);
    s->output_mgmt_serial++;
    if (s->output_mgmt_serial == 0) s->output_mgmt_serial = 1;

    struct om_manager_client *mc;
    wl_list_for_each(mc, &s->output_managers, link) {
        clear_manager_heads(mc);
        for (int i = 0; i < s->output_head_count && i < SWM_MAX_OUTPUT_HEADS; i++) {
            send_head_snapshot(mc, i);
        }
        zwlr_output_manager_v1_send_done(mc->resource, s->output_mgmt_serial);
    }
}

/* ---------- zwlr_output_configuration_head_v1 ---------- */

static void cfg_head_set_mode(struct wl_client *c, struct wl_resource *r,
                              struct wl_resource *mode_res) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_mode || ch->set_custom_mode) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "mode already set");
        return;
    }
    struct om_mode_inst *mi = wl_resource_get_user_data(mode_res);
    if (!mi || ch->head_idx < 0 || mi->head_idx != ch->head_idx) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_MODE,
                               "mode does not belong to head");
        return;
    }
    ch->set_mode = true;
    ch->mode_idx = mi->mode_idx;
}

static void cfg_head_set_custom_mode(struct wl_client *c, struct wl_resource *r,
                                     int32_t width, int32_t height, int32_t refresh) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_mode || ch->set_custom_mode) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "mode already set");
        return;
    }
    if (width <= 0 || height <= 0 || refresh < 0) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                               "invalid custom mode");
        return;
    }
    ch->set_custom_mode = true;
    ch->custom_w = width;
    ch->custom_h = height;
    ch->custom_refresh = refresh;
}

static void cfg_head_set_position(struct wl_client *c, struct wl_resource *r,
                                  int32_t x, int32_t y) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_position) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "position already set");
        return;
    }
    ch->set_position = true;
    ch->x = x;
    ch->y = y;
}

static void cfg_head_set_transform(struct wl_client *c, struct wl_resource *r, int32_t transform) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_transform) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "transform already set");
        return;
    }
    if (transform < WL_OUTPUT_TRANSFORM_NORMAL || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_TRANSFORM,
                               "invalid transform");
        return;
    }
    ch->set_transform = true;
    ch->transform = transform;
}

static void cfg_head_set_scale(struct wl_client *c, struct wl_resource *r, wl_fixed_t scale) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_scale) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "scale already set");
        return;
    }
    double sc = wl_fixed_to_double(scale);
    if (!isfinite(sc) || sc <= 0.0) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_SCALE,
                               "invalid scale");
        return;
    }
    ch->set_scale = true;
    ch->scale = sc;
}

static void cfg_head_set_adaptive_sync(struct wl_client *c, struct wl_resource *r, uint32_t state) {
    (void)c;
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch || !ch->cfg) return;
    if (ch->set_adaptive_sync) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "adaptive_sync already set");
        return;
    }
    if (state != ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED &&
        state != ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED) {
        wl_resource_post_error(r, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_ADAPTIVE_SYNC_STATE,
                               "invalid adaptive sync state");
        return;
    }
    ch->set_adaptive_sync = true;
    ch->adaptive_sync = state;
}

static const struct zwlr_output_configuration_head_v1_interface om_cfg_head_impl = {
    .set_mode = cfg_head_set_mode,
    .set_custom_mode = cfg_head_set_custom_mode,
    .set_position = cfg_head_set_position,
    .set_transform = cfg_head_set_transform,
    .set_scale = cfg_head_set_scale,
    .set_adaptive_sync = cfg_head_set_adaptive_sync,
};

static void cfg_head_resource_destroy(struct wl_resource *r) {
    struct om_config_head *ch = wl_resource_get_user_data(r);
    if (!ch) return;
    wl_list_remove(&ch->link);
    free(ch);
}

/* ---------- zwlr_output_configuration_v1 ---------- */

static bool cfg_has_head_res(const struct om_config *cfg, struct wl_resource *head_res) {
    struct om_config_head *ch;
    wl_list_for_each(ch, &cfg->heads, link) {
        if (ch->head_res == head_res) return true;
    }
    return false;
}

static void cfg_enable_head(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *head_res) {
    struct om_config *cfg = wl_resource_get_user_data(res);
    if (!cfg || cfg->used) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration already used");
        return;
    }
    struct om_head_inst *hi = wl_resource_get_user_data(head_res);
    int idx = (hi && hi->head_idx >= 0 && hi->head_idx < cfg->server->output_head_count)
        ? hi->head_idx : -1;
    if ((idx >= 0 && cfg->configured_mask[idx]) || cfg_has_head_res(cfg, head_res)) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
                               "head already configured");
        return;
    }
    if (cfg->head_count >= SWM_MAX_OUTPUT_HEADS * 2) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *chr = wl_resource_create(client,
                                                 &zwlr_output_configuration_head_v1_interface,
                                                 wl_resource_get_version(res), id);
    if (!chr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct om_config_head *ch = calloc(1, sizeof(*ch));
    if (!ch) {
        wl_resource_destroy(chr);
        wl_client_post_no_memory(client);
        return;
    }
    ch->cfg = cfg;
    ch->resource = chr;
    ch->head_res = head_res;
    ch->head_idx = idx;
    ch->enabled = true;
    cfg->head_count++;
    if (idx >= 0) cfg->configured_mask[idx] = true;
    wl_list_insert(cfg->heads.prev, &ch->link);
    wl_resource_set_implementation(chr, &om_cfg_head_impl, ch, cfg_head_resource_destroy);
}

static void cfg_disable_head(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *head_res) {
    (void)client;
    struct om_config *cfg = wl_resource_get_user_data(res);
    if (!cfg || cfg->used) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration already used");
        return;
    }
    struct om_head_inst *hi = wl_resource_get_user_data(head_res);
    int idx = (hi && hi->head_idx >= 0 && hi->head_idx < cfg->server->output_head_count)
        ? hi->head_idx : -1;
    if ((idx >= 0 && cfg->configured_mask[idx]) || cfg_has_head_res(cfg, head_res)) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
                               "head already configured");
        return;
    }
    if (cfg->head_count >= SWM_MAX_OUTPUT_HEADS * 2) {
        wl_client_post_no_memory(client);
        return;
    }
    struct om_config_head *ch = calloc(1, sizeof(*ch));
    if (!ch) {
        wl_client_post_no_memory(client);
        return;
    }
    ch->cfg = cfg;
    ch->head_res = head_res;
    ch->head_idx = idx;
    ch->enabled = false;
    cfg->head_count++;
    if (idx >= 0) cfg->configured_mask[idx] = true;
    wl_list_insert(cfg->heads.prev, &ch->link);
}

static void cfg_apply_or_test(struct wl_client *client, struct wl_resource *res, bool do_apply) {
    (void)client;
    struct om_config *cfg = wl_resource_get_user_data(res);
    if (!cfg || cfg->used) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration already used");
        return;
    }
    cfg->used = true;
    struct swm_server *s = cfg->server;

    if (cfg->serial != s->output_mgmt_serial) {
        zwlr_output_configuration_v1_send_cancelled(res);
        return;
    }

    for (int i = 0; i < s->output_head_count; i++) {
        if (!cfg->configured_mask[i]) {
            wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_UNCONFIGURED_HEAD,
                                   "head %s not configured", s->output_heads[i].name);
            return;
        }
    }

    if (s->session_lock_active) {
        zwlr_output_configuration_v1_send_failed(res);
        return;
    }

    int enabled_count = 0;
    struct om_config_head *primary_ch = NULL;
    struct om_config_head *ch;
    wl_list_for_each(ch, &cfg->heads, link) {
        if (ch->head_idx < 0 || ch->head_idx >= s->output_head_count) {
            zwlr_output_configuration_v1_send_cancelled(res);
            return;
        }
        if (ch->enabled) {
            const struct swm_output_head *h = &s->output_heads[ch->head_idx];
            enabled_count++;
            primary_ch = ch;
            if (ch->set_scale && (ch->scale < 0.5 || ch->scale > 4.0)) {
                zwlr_output_configuration_v1_send_failed(res);
                return;
            }
            if (ch->set_transform && ch->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
                zwlr_output_configuration_v1_send_failed(res);
                return;
            }
            if (ch->set_custom_mode) {
                zwlr_output_configuration_v1_send_failed(res);
                return;
            }
            if (ch->set_mode &&
                (ch->mode_idx < 0 || ch->mode_idx >= h->mode_count)) {
                zwlr_output_configuration_v1_send_failed(res);
                return;
            }
        }
    }
    /* Multi-CRTC compositor: require at least one enabled head */
    if (enabled_count < 1 || !primary_ch) {
        zwlr_output_configuration_v1_send_failed(res);
        return;
    }

    if (!do_apply) {
        zwlr_output_configuration_v1_send_succeeded(res);
        return;
    }

    /* Snapshot current head state for transactional rollback if backend rejects layout */
    struct swm_output_head saved_heads[SWM_MAX_OUTPUT_HEADS];
    int saved_head_count = s->output_head_count;
    int saved_active_idx = s->active_output_idx;
    enum swm_vrr_mode saved_vrr_mode = s->config.vrr_mode;
    if (saved_head_count > SWM_MAX_OUTPUT_HEADS) saved_head_count = SWM_MAX_OUTPUT_HEADS;
    if (saved_head_count > 0) {
        memcpy(saved_heads, s->output_heads, (size_t)saved_head_count * sizeof(saved_heads[0]));
    }

    bool changed = false;
    int first_enabled_idx = -1;
    int next_ws_slot = 0;

    wl_list_for_each(ch, &cfg->heads, link) {
        if (ch->head_idx < 0 || ch->head_idx >= s->output_head_count) continue;
        struct swm_output_head *h = &s->output_heads[ch->head_idx];
        bool was_enabled = h->enabled;
        if (h->enabled != ch->enabled) {
            h->enabled = ch->enabled;
            changed = true;
        }
        if (ch->enabled) {
            if (first_enabled_idx < 0) first_enabled_idx = ch->head_idx;
            if (!was_enabled) {
                h->active_workspace = next_ws_slot;
            }
            next_ws_slot++;
            if (ch->set_mode && ch->mode_idx >= 0 && ch->mode_idx < h->mode_count &&
                h->current_mode_idx != ch->mode_idx) {
                h->current_mode_idx = ch->mode_idx;
                changed = true;
            }
            if (ch->set_position && (h->x != ch->x || h->y != ch->y)) {
                h->x = ch->x;
                h->y = ch->y;
                changed = true;
            }
            if (ch->set_scale && fabs(h->scale - ch->scale) > 0.001) {
                h->scale = ch->scale;
                changed = true;
            }
            if (ch->set_adaptive_sync) {
                bool req_vrr = (ch->adaptive_sync == ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED);
                if (h->adaptive_sync != req_vrr) {
                    h->adaptive_sync = req_vrr;
                    changed = true;
                }
                if (ch->head_idx == first_enabled_idx) {
                    s->config.vrr_mode = req_vrr ? SWM_VRR_ON : SWM_VRR_OFF;
                }
            }
        } else {
            h->focused = false;
        }
    }

    if (s->active_output_idx < 0 || s->active_output_idx >= s->output_head_count ||
        !s->output_heads[s->active_output_idx].enabled) {
        s->active_output_idx = first_enabled_idx >= 0 ? first_enabled_idx : 0;
    }
    for (int i = 0; i < s->output_head_count; i++) {
        s->output_heads[i].focused = (i == s->active_output_idx && s->output_heads[i].enabled);
    }

    /* Apply to backend: multi-CRTC apply_output_layout if available, else single-head switch_output */
    if (s->backend && s->backend->ops && s->backend->ops->apply_output_layout) {
        if (!s->backend->ops->apply_output_layout(s->backend)) {
            if (saved_head_count > 0) {
                memcpy(s->output_heads, saved_heads,
                       (size_t)saved_head_count * sizeof(saved_heads[0]));
            }
            s->active_output_idx = saved_active_idx;
            s->config.vrr_mode = saved_vrr_mode;
            zwlr_output_configuration_v1_send_failed(res);
            return;
        }
        changed = true;
    } else if (enabled_count == 1 && first_enabled_idx >= 0) {
        const char *target_name = s->output_heads[first_enabled_idx].name;
        const char *cur_name = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
            ? s->backend->ops->get_output_name(s->backend) : NULL;
        if (cur_name && strcmp(cur_name, target_name) != 0) {
            if (!s->backend->ops->switch_output ||
                !s->backend->ops->switch_output(s->backend, target_name)) {
                if (saved_head_count > 0) {
                    memcpy(s->output_heads, saved_heads,
                           (size_t)saved_head_count * sizeof(saved_heads[0]));
                }
                s->active_output_idx = saved_active_idx;
                s->config.vrr_mode = saved_vrr_mode;
                zwlr_output_configuration_v1_send_failed(res);
                return;
            }
            changed = true;
        }
    }

    /* Persist remembered scales only after backend commit succeeds */
    wl_list_for_each(ch, &cfg->heads, link) {
        if (ch->enabled && ch->set_scale &&
            ch->head_idx >= 0 && ch->head_idx < s->output_head_count &&
            s->output_heads[ch->head_idx].enabled) {
            swm_output_scale_remember(s, s->output_heads[ch->head_idx].name, ch->scale);
        }
    }

    int active_idx = s->active_output_idx;
    if (active_idx >= 0 && active_idx < s->output_head_count && s->output_heads[active_idx].enabled) {
        struct swm_output_head *ph = &s->output_heads[active_idx];
        if (ph->scale > 0.0 && fabs(s->layout.scale - ph->scale) > 0.001) {
            double sc = ph->scale;
            int pw = (int)llround(s->layout.viewport_w * s->layout.scale);
            int ph_px = (int)llround(s->layout.viewport_h * s->layout.scale);
            if (s->backend && s->backend->ops && s->backend->ops->get_size) {
                s->backend->ops->get_size(s->backend, &pw, &ph_px);
            }
            s->config.output_scale = sc;
            swm_layout_resize_viewport(&s->layout, (double)pw / sc, (double)ph_px / sc, sc);
            swm_layer_arrange(s);
            swm_lock_surface_reconfigure(s);
            swm_cursor_on_scale_change(s);
            swm_fractional_scale_notify_all(s);
            swm_output_broadcast_scale(s);
            swm_configure_all_views(s);
        } else if (changed) {
            swm_outputs_sync_globals(s);
            swm_layer_arrange(s);
            swm_lock_surface_reconfigure(s);
            swm_output_broadcast_mode(s);
        }
        swm_ipc_mark_dirty(s);
        swm_schedule_redraw(s);
    }

    zwlr_output_configuration_v1_send_succeeded(res);
    if (changed) {
        swm_outputs_sync_globals(s);
        swm_output_mgmt_notify_all(s);
    }
}

static void cfg_apply(struct wl_client *c, struct wl_resource *r) {
    cfg_apply_or_test(c, r, true);
}

static void cfg_test(struct wl_client *c, struct wl_resource *r) {
    cfg_apply_or_test(c, r, false);
}

static void cfg_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct zwlr_output_configuration_v1_interface om_cfg_impl = {
    .enable_head = cfg_enable_head,
    .disable_head = cfg_disable_head,
    .apply = cfg_apply,
    .test = cfg_test,
    .destroy = cfg_destroy,
};

static void cfg_resource_destroy(struct wl_resource *r) {
    struct om_config *cfg = wl_resource_get_user_data(r);
    if (!cfg) return;
    struct om_config_head *ch, *tmp;
    wl_list_for_each_safe(ch, tmp, &cfg->heads, link) {
        wl_list_remove(&ch->link);
        if (ch->resource) {
            wl_resource_set_user_data(ch->resource, NULL);
        }
        free(ch);
    }
    free(cfg);
}

/* ---------- zwlr_output_manager_v1 ---------- */

static void om_create_configuration(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, uint32_t serial) {
    struct om_manager_client *mc = wl_resource_get_user_data(res);
    if (!mc) return;
    struct wl_resource *cr = wl_resource_create(client, &zwlr_output_configuration_v1_interface,
                                                wl_resource_get_version(res), id);
    if (!cr) {
        wl_client_post_no_memory(client);
        return;
    }
    struct om_config *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) {
        wl_resource_destroy(cr);
        wl_client_post_no_memory(client);
        return;
    }
    cfg->server = mc->server;
    cfg->resource = cr;
    cfg->serial = serial;
    wl_list_init(&cfg->heads);
    wl_resource_set_implementation(cr, &om_cfg_impl, cfg, cfg_resource_destroy);
}

static void om_stop(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    zwlr_output_manager_v1_send_finished(res);
    wl_resource_destroy(res);
}

static const struct zwlr_output_manager_v1_interface om_mgr_impl = {
    .create_configuration = om_create_configuration,
    .stop = om_stop,
};

static void om_manager_resource_destroy(struct wl_resource *r) {
    struct om_manager_client *mc = wl_resource_get_user_data(r);
    if (!mc) return;
    struct om_head_inst *hi, *htmp;
    wl_list_for_each_safe(hi, htmp, &mc->heads, link) {
        struct om_mode_inst *mi, *mtmp;
        wl_list_for_each_safe(mi, mtmp, &hi->modes, link) {
            wl_list_remove(&mi->link);
            wl_list_init(&mi->link);
            mi->head_idx = -1;
        }
        wl_list_remove(&hi->link);
        wl_list_init(&hi->link);
        hi->mgr = NULL;
        hi->head_idx = -1;
    }
    wl_list_remove(&mc->link);
    free(mc);
}

static void bind_output_manager(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
    struct swm_server *s = data;
    uint32_t v = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &zwlr_output_manager_v1_interface,
                                                 (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    struct om_manager_client *mc = calloc(1, sizeof(*mc));
    if (!mc) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    mc->server = s;
    mc->resource = res;
    wl_list_init(&mc->heads);
    wl_list_insert(s->output_managers.prev, &mc->link);
    wl_resource_set_implementation(res, &om_mgr_impl, mc, om_manager_resource_destroy);

    ensure_default_head(s);
    if (s->output_mgmt_serial == 0) s->output_mgmt_serial = 1;
    for (int i = 0; i < s->output_head_count && i < SWM_MAX_OUTPUT_HEADS; i++) {
        send_head_snapshot(mc, i);
    }
    zwlr_output_manager_v1_send_done(res, s->output_mgmt_serial);
}

bool swm_output_mgmt_init(struct swm_server *s) {
    if (!s || !s->display) return false;
    wl_list_init(&s->output_managers);
    s->output_mgmt_serial = 1;
    s->output_manager_global = wl_global_create(s->display, &zwlr_output_manager_v1_interface,
                                                4, s, bind_output_manager);
    return s->output_manager_global != NULL;
}
