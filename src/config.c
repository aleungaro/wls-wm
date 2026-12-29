#include "server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const DEFAULT_CONFIG_PARTS[] = {
    "# wls-wm configuration — Wayland Simple Window Manager (DRM/KMS + Vulkan)\n"
    "# Lookup order:\n"
    "#   1. --config <path> (or -c <path>)\n"
    "#   2. $WLS_WM_CONFIG\n"
    "#   3. $XDG_CONFIG_HOME/wls-wm/config.conf (default: ~/.config/wls-wm/config.conf)\n"
    "#\n"
    "# Output, backend & input options:\n"
    "#   backend        = auto | nested | drm  (auto picks DRM on TTY, nested under Wayland)\n"
    "#   output         = auto                 (or DRM connector name, e.g. DP-1, HDMI-A-1)\n"
    "#   resolution     = auto                 (DRM preferred mode; nested 1280x720; or WxH@Hz)\n"
    "#   scale          = 1.0                  (fractional HiDPI supported, e.g. 1.25, 1.5)\n"
    "#   output_rule    = DP-1, mode=2560x1440@144, scale=1.25  (per-output mode/scale/enabled)\n"
    "#   vrr            = auto | on | off      (Adaptive Sync on VRR-capable DRM monitors)\n"
    "#   direct_scanout = true | false         (zero-copy fullscreen DRM scanout bypass)\n"
    "#   mod            = auto | alt | super   (auto = Alt nested, Super on bare-metal TTY)\n"
    "#   center_mode    = on-overflow | always | never\n"
    "#   widths         = 33%, 50%, 66%, 100%  (supports % and px, e.g. 960px)\n"
    "#   edge_dwell_ms  = 220                  (Enlightenment hot-edge dwell delay)\n"
    "#   gap            = 12                   (logical gap between columns/windows: 0..64)\n"
    "#   corner_radius  = 10                   (window corner radius in logical px: 0..32)\n"
    "#   natural_scroll = false                (libinput touchpad/wheel natural scrolling)\n"
    "#   tap_to_click   = true                 (libinput touchpad tap-to-click)\n"
    "#   accel_speed    = 0.0                  (libinput pointer speed: -1.0..1.0)\n"
    "#   xkb_layout     = us                   (XKB keyboard layout, e.g. us, br, us,br)\n"
    "#   xkb_variant    =                      (optional XKB variant, e.g. intl)\n"
    "#   xkb_options    =                      (optional XKB options, e.g. grp:alt_shift_toggle)\n"
    "#   repeat_rate         = 35              (key repeat rate in Hz: 1..200)\n"
    "#   repeat_delay        = 250             (key repeat delay in ms: 50..2000)\n"
    "#   focus_follows_mouse = false           (focus hovered window without clicking)\n"
    "#   background_color    = #14171E         (canvas clear color in #RRGGBB)\n"
    "#   focus_ring_color    = #7FC8FF         (active window ring color in #RRGGBB)\n"
    "#\n"
    "# Startup commands (executed once on launch with WAYLAND_DISPLAY & WLS_WM_SOCKET):\n"
    "#   exec = sh -c 'command -v wls-topbar >/dev/null && exec wls-topbar'\n"
    "#\n"
    "# Enlightenment Remember window rules:\n"
    "#   rule = app_id:mpv, floating=true, sticky=true, width=640px, height=360px\n"
    "#   rule = title:Picture-in-Picture, floating=true, sticky=true\n"
    "#\n"
    "# Modifiers: Mod, Alt, Super, Shift, Ctrl\n"
    "# Edges: top-left, top-right, bottom-left, bottom-right, left, right, top, bottom\n"
    "# Actions:\n"
    "#   spawn <cmd...> | focus-left | focus-right | focus-up | focus-down\n"
    "#   workspace-up | workspace-down | focus-workspace <N> | focus-column <N> (0-based)\n"
    "#   move-left | move-right | move-workspace-up | move-workspace-down | move-to-workspace <N>\n"
    "#   consume-window | expel-window | cycle-width | maximize-column | toggle-fullscreen\n"
    "#   resize-grow | resize-shrink | center-column | toggle-floating | toggle-sticky\n"
    "#   toggle-overview | toggle-scratchpad | focus-previous | switch-kb-layout\n"
    "#   close | show-hotkeys | reload-config\n"
    "#   output-off | output-on | output-scale <f> | switch-output [name] | quit\n"
    "\n"
    "backend        = auto\n"
    "output         = auto\n"
    "resolution     = auto\n"
    "scale          = 1.0\n"
    "vrr            = auto\n"
    "direct_scanout = true\n"
    "mod            = auto\n"
    "center_mode    = on-overflow\n"
    "widths         = 33%, 50%, 66%, 100%\n"
    "edge_dwell_ms  = 220\n"
    "natural_scroll = false\n"
    "tap_to_click   = true\n"
    "accel_speed    = 0.0\n"
    "\n",
    "# Enlightenment-style Remember window rules\n"
    "rule = app_id:mpv, floating=true, sticky=true, width=640px, height=360px\n"
    "rule = title:Picture-in-Picture, floating=true, sticky=true, width=560px, height=315px\n"
    "\n"
    "# Enlightenment-style hot corner / edge bindings\n"
    "edge = top-left, toggle-overview\n"
    "\n"
    "# Startup applications\n"
    "exec = sh -c 'command -v wls-topbar >/dev/null && exec wls-topbar'\n"
    "\n"
    "# Keybindings\n"
    "bind = Mod+Return,         spawn wls-term\n"
    "bind = Mod+d,              spawn sh -c 'for l in fuzzel wmenu-run rofi; do if command -v \"$l\" >/dev/null; then [ \"$l\" = rofi ] && exec rofi -show drun || exec \"$l\"; fi; done'\n"
    "bind = Mod+b,              spawn sh -c 'b=$(xdg-settings get default-web-browser 2>/dev/null); if command -v gtk-launch >/dev/null && [ -n \"$b\" ]; then exec gtk-launch \"$b\"; else exec xdg-open https://; fi'\n"
    "bind = Mod+Tab,            toggle-overview\n"
    "bind = Mod+w,              spawn wls-window-switcher\n"
    "bind = Mod+grave,          focus-previous\n"
    "bind = Mod+u,              toggle-scratchpad\n"
    "bind = Mod+Shift+u,        scratchpad-add\n"
    "bind = Mod+Ctrl+u,         scratchpad-next\n"
    "bind = Mod+p,              switch-output\n"
    "bind = Mod+h,              focus-left\n"
    "bind = Mod+Left,           focus-left\n"
    "bind = Mod+l,              focus-right\n"
    "bind = Mod+Right,          focus-right\n"
    "bind = Mod+k,              focus-up\n"
    "bind = Mod+Up,             focus-up\n"
    "bind = Mod+j,              focus-down\n"
    "bind = Mod+Down,           focus-down\n"
    "bind = Mod+Shift+h,        move-left\n"
    "bind = Mod+Shift+l,        move-right\n"
    "bind = Mod+Shift+k,        move-workspace-up\n"
    "bind = Mod+Shift+j,        move-workspace-down\n"
    "bind = Mod+bracketleft,    consume-window\n"
    "bind = Mod+bracketright,   expel-window\n"
    "bind = Mod+r,              cycle-width\n"
    "bind = Mod+f,              maximize-column\n"
    "bind = Mod+Shift+f,        toggle-fullscreen\n"
    "bind = Mod+equal,          resize-grow\n"
    "bind = Mod+minus,          resize-shrink\n"
    "bind = Mod+c,              center-column\n"
    "bind = Mod+v,              toggle-floating\n"
    "bind = Mod+s,              toggle-sticky\n"
    "bind = Mod+q,              close\n"
    "bind = Mod+Shift+q,        spawn swaylock -f\n"
    "bind = Mod+F1,             show-hotkeys\n"
    "bind = Mod+Shift+question, show-hotkeys\n"
    "bind = Mod+Shift+r,        reload-config\n"
    "bind = Mod+Shift+e,        quit\n"
    "\n"
    "# Direct workspace / column binds (0-based index):\n"
    "bind = Mod+1,              focus-workspace 0\n"
    "bind = Mod+2,              focus-workspace 1\n"
    "bind = Mod+3,              focus-workspace 2\n"
    "bind = Mod+4,              focus-workspace 3\n"
    "bind = Mod+5,              focus-workspace 4\n"
    "bind = Mod+Shift+1,        move-to-workspace 0\n"
    "bind = Mod+Shift+2,        move-to-workspace 1\n"
    "bind = Mod+Shift+3,        move-to-workspace 2\n"
    "bind = Mod+Shift+4,        move-to-workspace 3\n"
    "bind = Mod+Shift+5,        move-to-workspace 4\n"
    "# bind = Mod+Alt+1,          focus-column 0\n"
    "\n"
    "# Media & brightness keys (SIGUSR1 refreshes wls-topbar instantly):\n"
    "bind = XF86AudioRaiseVolume,  spawn wpctl set-volume -l 1.5 @DEFAULT_AUDIO_SINK@ 5%+ && pkill -USR1 wls-topbar\n"
    "bind = XF86AudioLowerVolume,  spawn wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%- && pkill -USR1 wls-topbar\n"
    "bind = XF86AudioMute,         spawn wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle && pkill -USR1 wls-topbar\n"
    "bind = XF86AudioMicMute,      spawn wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle && pkill -USR1 wls-topbar\n"
    "bind = XF86MonBrightnessUp,   spawn brightnessctl -c backlight set 5%+ && pkill -USR1 wls-topbar\n"
    "bind = XF86MonBrightnessDown, spawn brightnessctl -c backlight set 5%- && pkill -USR1 wls-topbar\n"
    "bind = Print,                 spawn sh -c 'mkdir -p \"${XDG_PICTURES_DIR:-$HOME/Pictures}\" && grim \"${XDG_PICTURES_DIR:-$HOME/Pictures}/screenshot-$(date +%Y%m%d-%H%M%S).png\"'\n"
    "bind = Shift+Print,           spawn sh -c 'mkdir -p \"${XDG_PICTURES_DIR:-$HOME/Pictures}\" && grim -g \"$(slurp)\" \"${XDG_PICTURES_DIR:-$HOME/Pictures}/screenshot-$(date +%Y%m%d-%H%M%S).png\"'\n"
};

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static bool streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static void set_default_widths(struct swm_config *cfg) {
    cfg->width_preset_count = 4;
    cfg->width_presets[0] = (struct swm_width_preset){ 0.3333333333, false };
    cfg->width_presets[1] = (struct swm_width_preset){ 0.5,          false };
    cfg->width_presets[2] = (struct swm_width_preset){ 0.6666666667, false };
    cfg->width_presets[3] = (struct swm_width_preset){ 1.0,          false };
}

static void add_bind(struct swm_config *cfg, uint32_t mods, xkb_keysym_t sym,
                     enum swm_action_type action, const char *arg) {
    if (cfg->bind_count >= SWM_MAX_BINDS) return;
    struct swm_keybind *b = &cfg->binds[cfg->bind_count++];
    b->mods = mods;
    b->sym = xkb_keysym_to_lower(sym);
    b->action = action;
    b->arg = arg ? strdup(arg) : NULL;
}

static void add_edge_bind(struct swm_config *cfg, enum swm_edge_zone zone,
                          enum swm_action_type action, const char *arg) {
    if (cfg->edge_bind_count >= SWM_MAX_EDGE_BINDS || zone == SWM_EDGE_NONE) return;
    struct swm_edge_bind *eb = &cfg->edge_binds[cfg->edge_bind_count++];
    eb->zone = zone;
    eb->action = action;
    eb->arg = arg ? strdup(arg) : NULL;
}

void swm_config_free(struct swm_config *cfg) {
    if (!cfg) return;
    for (int i = 0; i < cfg->bind_count; i++) {
        free(cfg->binds[i].arg);
        cfg->binds[i].arg = NULL;
    }
    cfg->bind_count = 0;
    for (int i = 0; i < cfg->edge_bind_count; i++) {
        free(cfg->edge_binds[i].arg);
        cfg->edge_binds[i].arg = NULL;
    }
    cfg->edge_bind_count = 0;
    for (int i = 0; i < cfg->rule_count; i++) {
        free(cfg->rules[i].match_app_id);
        free(cfg->rules[i].match_title);
        cfg->rules[i].match_app_id = NULL;
        cfg->rules[i].match_title = NULL;
    }
    cfg->rule_count = 0;
    for (int i = 0; i < cfg->autostart_count; i++) {
        free(cfg->autostart[i]);
        cfg->autostart[i] = NULL;
    }
    cfg->autostart_count = 0;
    free(cfg->output_name);
    cfg->output_name = NULL;
    free(cfg->xkb_layout);
    cfg->xkb_layout = NULL;
    free(cfg->xkb_variant);
    cfg->xkb_variant = NULL;
    free(cfg->xkb_options);
    cfg->xkb_options = NULL;
    free(cfg->theme_path);
    cfg->theme_path = NULL;
    free(cfg->path);
    cfg->path = NULL;
}

void swm_config_resolve_mod(struct swm_config *cfg, bool is_drm) {
    if (!cfg) return;
    if (cfg->mod_auto) {
        cfg->mod_mask = is_drm ? SWM_MOD_SUPER : SWM_MOD_ALT;
    }
    for (int i = 0; i < cfg->bind_count; i++) {
        if (cfg->binds[i].mods & (uint32_t)SWM_MOD_DEFAULT) {
            cfg->binds[i].mods &= ~(uint32_t)SWM_MOD_DEFAULT;
            cfg->binds[i].mods |= cfg->mod_mask;
        }
    }
}

void swm_config_init_defaults(struct swm_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mod_mask = SWM_MOD_ALT;
    cfg->mod_auto = true;
    cfg->backend_pref = SWM_BACKEND_AUTO;
    cfg->vrr_mode = SWM_VRR_AUTO;
    cfg->direct_scanout = true;
    cfg->natural_scroll = false;
    cfg->tap_to_click = true;
    cfg->accel_speed = 0.0;
    cfg->focus_follows_mouse = false;
    cfg->background_color = 0x14171Eu;
    cfg->focus_ring_color = 0x7FC8FFu;
    cfg->fg_color = 0xDCE3F0u;
    cfg->muted_color = 0x7A8599u;
    cfg->border_color = 0x2C3444u;
    cfg->has_fg_color = true;
    cfg->has_muted_color = true;
    cfg->has_border_color = true;
    cfg->repeat_rate = 35;
    cfg->repeat_delay = 250;
    cfg->output_res_auto = true;
    cfg->output_w = 1280;
    cfg->output_h = 720;
    cfg->output_hz = 60;
    cfg->output_scale = 1.0;
    cfg->center_mode = SWM_CENTER_ON_OVERFLOW;
    cfg->edge_dwell_ms = 220;
    cfg->gap = 12.0;
    cfg->corner_radius = 10.0;
    set_default_widths(cfg);

    add_edge_bind(cfg, SWM_EDGE_TOP_LEFT, SWM_ACT_TOGGLE_OVERVIEW, NULL);

    uint32_t m = SWM_MOD_DEFAULT;
    add_bind(cfg, m,                 XKB_KEY_Return,       SWM_ACT_SPAWN,           "wls-term");
    add_bind(cfg, m,                 XKB_KEY_d,            SWM_ACT_SPAWN,
             "sh -c 'for l in fuzzel wmenu-run rofi; do if command -v \"$l\" >/dev/null; then [ \"$l\" = rofi ] && exec rofi -show drun || exec \"$l\"; fi; done'");
    add_bind(cfg, m,                 XKB_KEY_b,            SWM_ACT_SPAWN,
             "sh -c 'b=$(xdg-settings get default-web-browser 2>/dev/null); if command -v gtk-launch >/dev/null && [ -n \"$b\" ]; then exec gtk-launch \"$b\"; else exec xdg-open https://; fi'");
    add_bind(cfg, m,                 XKB_KEY_Tab,          SWM_ACT_TOGGLE_OVERVIEW, NULL);
    add_bind(cfg, m,                 XKB_KEY_w,            SWM_ACT_SPAWN,           "wls-window-switcher");
    add_bind(cfg, m,                 XKB_KEY_grave,        SWM_ACT_FOCUS_PREVIOUS,  NULL);
    add_bind(cfg, m,                 XKB_KEY_u,            SWM_ACT_TOGGLE_SCRATCHPAD, NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_u,            SWM_ACT_SCRATCHPAD_ADD,  NULL);
    add_bind(cfg, m | SWM_MOD_CTRL,  XKB_KEY_u,            SWM_ACT_SCRATCHPAD_NEXT, NULL);
    add_bind(cfg, m,                 XKB_KEY_p,            SWM_ACT_SWITCH_OUTPUT,   NULL);
    add_bind(cfg, m,                 XKB_KEY_h,            SWM_ACT_FOCUS_LEFT,      NULL);
    add_bind(cfg, m,                 XKB_KEY_Left,         SWM_ACT_FOCUS_LEFT,      NULL);
    add_bind(cfg, m,                 XKB_KEY_l,            SWM_ACT_FOCUS_RIGHT,     NULL);
    add_bind(cfg, m,                 XKB_KEY_Right,        SWM_ACT_FOCUS_RIGHT,     NULL);
    add_bind(cfg, m,                 XKB_KEY_k,            SWM_ACT_FOCUS_UP,        NULL);
    add_bind(cfg, m,                 XKB_KEY_Up,           SWM_ACT_FOCUS_UP,        NULL);
    add_bind(cfg, m,                 XKB_KEY_j,            SWM_ACT_FOCUS_DOWN,      NULL);
    add_bind(cfg, m,                 XKB_KEY_Down,         SWM_ACT_FOCUS_DOWN,      NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_h,            SWM_ACT_MOVE_LEFT,       NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_l,            SWM_ACT_MOVE_RIGHT,      NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_k,            SWM_ACT_MOVE_WS_UP,      NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_j,            SWM_ACT_MOVE_WS_DOWN,    NULL);
    add_bind(cfg, m,                 XKB_KEY_bracketleft,  SWM_ACT_CONSUME_WINDOW,  NULL);
    add_bind(cfg, m,                 XKB_KEY_bracketright, SWM_ACT_EXPEL_WINDOW,    NULL);
    add_bind(cfg, m,                 XKB_KEY_r,            SWM_ACT_CYCLE_WIDTH,       NULL);
    add_bind(cfg, m,                 XKB_KEY_f,            SWM_ACT_MAXIMIZE_COLUMN,   NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_f,            SWM_ACT_TOGGLE_FULLSCREEN, NULL);
    add_bind(cfg, m,                 XKB_KEY_equal,        SWM_ACT_RESIZE_GROW,       NULL);
    add_bind(cfg, m,                 XKB_KEY_minus,        SWM_ACT_RESIZE_SHRINK,     NULL);
    add_bind(cfg, m,                 XKB_KEY_c,            SWM_ACT_CENTER_COLUMN,     NULL);
    add_bind(cfg, m,                 XKB_KEY_v,            SWM_ACT_TOGGLE_FLOATING, NULL);
    add_bind(cfg, m,                 XKB_KEY_s,            SWM_ACT_TOGGLE_STICKY,   NULL);
    add_bind(cfg, m,                 XKB_KEY_q,            SWM_ACT_CLOSE,           NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_q,            SWM_ACT_SPAWN,           "swaylock -f");
    add_bind(cfg, m,                 XKB_KEY_F1,           SWM_ACT_SHOW_HOTKEYS,    NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_question,     SWM_ACT_SHOW_HOTKEYS,    NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_r,            SWM_ACT_RELOAD_CONFIG,   NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_e,            SWM_ACT_QUIT,            NULL);
    add_bind(cfg, m,                 XKB_KEY_1,            SWM_ACT_FOCUS_WORKSPACE, "0");
    add_bind(cfg, m,                 XKB_KEY_2,            SWM_ACT_FOCUS_WORKSPACE, "1");
    add_bind(cfg, m,                 XKB_KEY_3,            SWM_ACT_FOCUS_WORKSPACE, "2");
    add_bind(cfg, m,                 XKB_KEY_4,            SWM_ACT_FOCUS_WORKSPACE, "3");
    add_bind(cfg, m,                 XKB_KEY_5,            SWM_ACT_FOCUS_WORKSPACE, "4");
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_1,            SWM_ACT_MOVE_TO_WORKSPACE, "0");
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_2,            SWM_ACT_MOVE_TO_WORKSPACE, "1");
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_3,            SWM_ACT_MOVE_TO_WORKSPACE, "2");
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_4,            SWM_ACT_MOVE_TO_WORKSPACE, "3");
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_5,            SWM_ACT_MOVE_TO_WORKSPACE, "4");
    add_bind(cfg, 0,                 XKB_KEY_XF86AudioRaiseVolume,  SWM_ACT_SPAWN,
             "wpctl set-volume -l 1.5 @DEFAULT_AUDIO_SINK@ 5%+ && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_XF86AudioLowerVolume,  SWM_ACT_SPAWN,
             "wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%- && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_XF86AudioMute,         SWM_ACT_SPAWN,
             "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_XF86AudioMicMute,      SWM_ACT_SPAWN,
             "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_XF86MonBrightnessUp,   SWM_ACT_SPAWN,
             "brightnessctl -c backlight set 5%+ && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_XF86MonBrightnessDown, SWM_ACT_SPAWN,
             "brightnessctl -c backlight set 5%- && pkill -USR1 wls-topbar");
    add_bind(cfg, 0,                 XKB_KEY_Print,                 SWM_ACT_SPAWN,
             "sh -c 'mkdir -p \"${XDG_PICTURES_DIR:-$HOME/Pictures}\" && grim \"${XDG_PICTURES_DIR:-$HOME/Pictures}/screenshot-$(date +%Y%m%d-%H%M%S).png\"'");
    add_bind(cfg, SWM_MOD_SHIFT,     XKB_KEY_Print,                 SWM_ACT_SPAWN,
             "sh -c 'mkdir -p \"${XDG_PICTURES_DIR:-$HOME/Pictures}\" && grim -g \"$(slurp)\" \"${XDG_PICTURES_DIR:-$HOME/Pictures}/screenshot-$(date +%Y%m%d-%H%M%S).png\"'");
}

static bool parse_dimension_spec(const char *str, struct swm_width_preset *out) {
    char *end = NULL;
    double v = strtod(str, &end);
    if (end == str || v <= 0.0) return false;
    while (*end && isspace((unsigned char)*end)) end++;

    if (strcmp(end, "%") == 0) {
        if (v < 10.0 || v > 100.0) return false;
        out->value = v / 100.0;
        out->is_px = false;
        return true;
    } else if (streq_ci(end, "px")) {
        if (v < 120.0 || v > 7680.0) return false;
        out->value = v;
        out->is_px = true;
        return true;
    } else if (*end == '\0' && v > 0.05 && v <= 1.0) {
        out->value = v;
        out->is_px = false;
        return true;
    }
    return false;
}

static bool parse_resolution(const char *val, bool *out_auto,
                             int *out_w, int *out_h, int *out_hz) {
    if (streq_ci(val, "auto")) {
        if (out_auto) *out_auto = true;
        *out_w = 1280;
        *out_h = 720;
        *out_hz = 60;
        return true;
    }
    int w = 0, h = 0, hz = 60;
    char extra = '\0';
    int n = sscanf(val, "%dx%d@%d%c", &w, &h, &hz, &extra);
    if (n != 3) {
        hz = 60;
        n = sscanf(val, "%dx%d%c", &w, &h, &extra);
        if (n != 2) return false;
    }
    if (w < 320 || w > 7680 || h < 240 || h > 4320 || hz < 24 || hz > 500) {
        return false;
    }
    if (out_auto) *out_auto = false;
    *out_w = w;
    *out_h = h;
    *out_hz = hz;
    return true;
}

static bool parse_bool(const char *val, bool *out) {
    if (streq_ci(val, "true") || streq_ci(val, "on") || streq_ci(val, "yes") || strcmp(val, "1") == 0) {
        *out = true;
        return true;
    }
    if (streq_ci(val, "false") || streq_ci(val, "off") || streq_ci(val, "no") || strcmp(val, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool parse_hex_color(const char *val, uint32_t *out) {
    if (!val || val[0] != '#') return false;
    size_t len = strlen(val);
    if (len != 7 && len != 9) return false;
    uint32_t rgb = 0;
    for (int i = 1; i < 7; i++) {
        unsigned char c = (unsigned char)val[i];
        uint32_t nib;
        if (c >= '0' && c <= '9')      nib = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') nib = (uint32_t)(c - 'A' + 10);
        else return false;
        rgb = (rgb << 4) | nib;
    }
    if (len == 9) {
        /* Validate trailing alpha hex digits when shared #RRGGBBAA token is used */
        for (int i = 7; i < 9; i++) {
            unsigned char c = (unsigned char)val[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                return false;
            }
        }
    }
    *out = rgb;
    return true;
}

static bool expand_tilde_path(const char *in, char *out, size_t cap) {
    if (!in || !out || cap == 0 || in[0] == '\0') return false;
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') return false;
        int n = snprintf(out, cap, "%s%s", home, in + 1);
        return n > 0 && (size_t)n < cap;
    }
    int n = snprintf(out, cap, "%s", in);
    return n > 0 && (size_t)n < cap;
}

static bool load_theme_file(struct swm_config *cfg, const char *raw_path) {
    char path[560];
    if (!expand_tilde_path(raw_path, path, sizeof(path))) {
        swm_log(SWM_LOG_ERROR, "config", "invalid theme path '%s'", raw_path ? raw_path : "");
        return false;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        swm_log(SWM_LOG_ERROR, "config", "failed to open theme '%s': %s", path, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 65536) {
        swm_log(SWM_LOG_ERROR, "config", "invalid theme file '%s' (must be regular file <= 64KiB)", path);
        close(fd);
        return false;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return false;
    }

    char line[512];
    int lineno = 0;
    size_t total_read = 0;
    bool ok = true;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t rlen = strlen(line);
        total_read += rlen;
        if (rlen == sizeof(line) - 1 && line[rlen - 1] != '\n') {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
                total_read++;
                if (total_read > 65536u) break;
            }
        }
        if (total_read > 65536u) {
            swm_log(SWM_LOG_ERROR, "config", "theme file '%s' exceeds 64KiB read cap", path);
            ok = false;
            break;
        }
        char *s = trim(line);
        if (*s == '\0' || *s == '#') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            swm_log(SWM_LOG_ERROR, "config", "theme %s:%d: expected 'key = #RRGGBB'", path, lineno);
            ok = false;
            break;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);
        for (char *p = val; *p; p++) {
            if (*p == '#' && p > val && isspace((unsigned char)p[-1])) {
                *p = '\0';
                val = trim(val);
                break;
            }
        }
        if (streq_ci(key, "theme")) {
            swm_log(SWM_LOG_ERROR, "config", "theme %s:%d: nested theme includes are disallowed (depth=1)",
                    path, lineno);
            ok = false;
            break;
        }

        uint32_t col = 0;
        if (streq_ci(key, "bg")) {
            if (!parse_hex_color(val, &col)) { ok = false; break; }
            cfg->background_color = col;
        } else if (streq_ci(key, "fg")) {
            if (!parse_hex_color(val, &col)) { ok = false; break; }
            cfg->fg_color = col;
            cfg->has_fg_color = true;
        } else if (streq_ci(key, "accent")) {
            if (!parse_hex_color(val, &col)) { ok = false; break; }
            cfg->focus_ring_color = col;
        } else if (streq_ci(key, "muted")) {
            if (!parse_hex_color(val, &col)) { ok = false; break; }
            cfg->muted_color = col;
            cfg->has_muted_color = true;
        } else if (streq_ci(key, "border")) {
            if (!parse_hex_color(val, &col)) { ok = false; break; }
            cfg->border_color = col;
            cfg->has_border_color = true;
        } else {
            swm_log(SWM_LOG_WARN, "config", "theme %s:%d: ignoring unknown token '%s'", path, lineno, key);
        }
    }
    fclose(f);
    if (!ok) {
        swm_log(SWM_LOG_ERROR, "config", "theme %s:%d: invalid theme entry", path, lineno);
        return false;
    }
    free(cfg->theme_path);
    cfg->theme_path = strdup(path);
    return true;
}

static void load_default_theme_if_present(struct swm_config *cfg) {
    if (!cfg) return;
    char path[560];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n = 0;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(path, sizeof(path), "%s/wls/theme.conf", xdg);
    } else if (home && home[0] != '\0') {
        n = snprintf(path, sizeof(path), "%s/.config/wls/theme.conf", home);
    } else {
        return;
    }
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    if (access(path, R_OK) != 0) return;
    if (!load_theme_file(cfg, path)) {
        swm_log(SWM_LOG_WARN, "config", "ignoring malformed shared theme '%s'", path);
    }
}

static bool parse_output_rule(struct swm_config *cfg, char *val) {
    if (cfg->output_rule_count >= SWM_MAX_OUTPUT_RULES) return true;
    struct swm_output_rule r;
    memset(&r, 0, sizeof(r));

    char *tok = val;
    bool got_name = false;
    while (tok && *tok) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        char *item = trim(tok);
        tok = comma ? (comma + 1) : NULL;
        if (*item == '\0') continue;

        if (!got_name) {
            if (strlen(item) >= sizeof(r.name)) return false;
            for (const char *p = item; *p; p++) {
                if (isspace((unsigned char)*p) || *p == '=') return false;
            }
            snprintf(r.name, sizeof(r.name), "%s", item);
            got_name = true;
            continue;
        }
        char *eq = strchr(item, '=');
        if (!eq) return false;
        *eq = '\0';
        char *k = trim(item);
        char *v = trim(eq + 1);
        if (streq_ci(k, "mode") || streq_ci(k, "resolution")) {
            bool is_auto = false;
            if (!parse_resolution(v, &is_auto, &r.width, &r.height, &r.hz) || is_auto) {
                return false;
            }
            r.has_mode = true;
        } else if (streq_ci(k, "scale")) {
            char *end = NULL;
            double sc = strtod(v, &end);
            if (end == v || *trim(end) != '\0' || !isfinite(sc) || sc < 0.5 || sc > 4.0) {
                return false;
            }
            r.scale = sc;
            r.has_scale = true;
        } else if (streq_ci(k, "enabled")) {
            if (!parse_bool(v, &r.enabled)) return false;
            r.has_enabled = true;
        } else {
            return false;
        }
    }
    if (!got_name || (!r.has_mode && !r.has_scale && !r.has_enabled)) return false;
    cfg->output_rules[cfg->output_rule_count++] = r;
    return true;
}

static bool parse_rule(struct swm_config *cfg, char *val) {
    if (cfg->rule_count >= SWM_MAX_RULES) return true;
    struct swm_window_rule r;
    memset(&r, 0, sizeof(r));

    char *tok = val;
    while (tok && *tok) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        char *item = trim(tok);
        tok = comma ? (comma + 1) : NULL;
        if (*item == '\0') continue;

        if (strncasecmp(item, "app_id:", 7) == 0) {
            char *pat = trim(item + 7);
            if (*pat == '\0') goto fail;
            free(r.match_app_id);
            r.match_app_id = strdup(pat);
        } else if (strncasecmp(item, "title:", 6) == 0) {
            char *pat = trim(item + 6);
            if (*pat == '\0') goto fail;
            free(r.match_title);
            r.match_title = strdup(pat);
        } else {
            char *eq = strchr(item, '=');
            if (!eq) goto fail;
            *eq = '\0';
            char *k = trim(item);
            char *v = trim(eq + 1);

            if (streq_ci(k, "width")) {
                if (!parse_dimension_spec(v, &r.width)) goto fail;
                r.has_width = true;
            } else if (streq_ci(k, "height")) {
                if (!parse_dimension_spec(v, &r.height)) goto fail;
                r.has_height = true;
            } else if (streq_ci(k, "floating")) {
                if (!parse_bool(v, &r.floating)) goto fail;
                r.has_floating = true;
            } else if (streq_ci(k, "sticky")) {
                if (!parse_bool(v, &r.sticky)) goto fail;
                r.has_sticky = true;
            } else if (streq_ci(k, "center")) {
                if (!parse_bool(v, &r.center)) goto fail;
                r.has_center = true;
            } else if (streq_ci(k, "workspace")) {
                char *end = NULL;
                long ws = strtol(v, &end, 10);
                if (end == v || ws < 0 || ws > 16) goto fail;
                r.workspace = (int)ws;
                r.has_workspace = true;
            } else {
                goto fail;
            }
        }
    }

    if (!r.match_app_id && !r.match_title) goto fail;
    cfg->rules[cfg->rule_count++] = r;
    return true;

fail:
    free(r.match_app_id);
    free(r.match_title);
    return false;
}

static bool parse_mod_spec(char *val, bool *out_auto, uint32_t *out_mask) {
    if (streq_ci(val, "auto")) {
        *out_auto = true;
        *out_mask = SWM_MOD_ALT;
        return true;
    }
    uint32_t mask = 0;
    char *tok = val;
    while (tok && *tok) {
        char *plus = strchr(tok, '+');
        if (plus) *plus = '\0';
        char *part = trim(tok);
        tok = plus ? (plus + 1) : NULL;
        if (*part == '\0') continue;

        if (streq_ci(part, "alt") || streq_ci(part, "mod1")) {
            mask |= SWM_MOD_ALT;
        } else if (streq_ci(part, "super") || streq_ci(part, "logo") || streq_ci(part, "mod4")) {
            mask |= SWM_MOD_SUPER;
        } else if (streq_ci(part, "ctrl") || streq_ci(part, "control")) {
            mask |= SWM_MOD_CTRL;
        } else if (streq_ci(part, "shift")) {
            mask |= SWM_MOD_SHIFT;
        } else {
            return false;
        }
    }
    if (mask == 0) return false;
    *out_auto = false;
    *out_mask = mask;
    return true;
}

static bool parse_combo(const struct swm_config *cfg, char *combo,
                        uint32_t *out_mods, xkb_keysym_t *out_sym) {
    uint32_t mods = 0;
    xkb_keysym_t sym = XKB_KEY_NoSymbol;

    char *tok = combo;
    while (tok && *tok) {
        char *plus = strchr(tok, '+');
        if (plus) *plus = '\0';
        char *part = trim(tok);
        tok = plus ? (plus + 1) : NULL;

        if (*part == '\0') continue;

        if (streq_ci(part, "Mod")) {
            mods |= cfg->mod_auto ? SWM_MOD_DEFAULT : cfg->mod_mask;
        } else if (streq_ci(part, "Alt") || streq_ci(part, "Mod1")) {
            mods |= SWM_MOD_ALT;
        } else if (streq_ci(part, "Super") || streq_ci(part, "Logo") || streq_ci(part, "Mod4")) {
            mods |= SWM_MOD_SUPER;
        } else if (streq_ci(part, "Shift")) {
            mods |= SWM_MOD_SHIFT;
        } else if (streq_ci(part, "Ctrl") || streq_ci(part, "Control")) {
            mods |= SWM_MOD_CTRL;
        } else {
            if (sym != XKB_KEY_NoSymbol) return false;
            sym = xkb_keysym_from_name(part, XKB_KEYSYM_CASE_INSENSITIVE);
            if (sym == XKB_KEY_NoSymbol) return false;
        }
    }

    if (sym == XKB_KEY_NoSymbol) return false;
    *out_mods = mods;
    *out_sym = xkb_keysym_to_lower(sym);
    return true;
}

static enum swm_edge_zone parse_edge_zone(const char *s) {
    if (streq_ci(s, "top-left"))     return SWM_EDGE_TOP_LEFT;
    if (streq_ci(s, "top-right"))    return SWM_EDGE_TOP_RIGHT;
    if (streq_ci(s, "bottom-left"))  return SWM_EDGE_BOTTOM_LEFT;
    if (streq_ci(s, "bottom-right")) return SWM_EDGE_BOTTOM_RIGHT;
    if (streq_ci(s, "left"))         return SWM_EDGE_LEFT;
    if (streq_ci(s, "right"))        return SWM_EDGE_RIGHT;
    if (streq_ci(s, "top"))          return SWM_EDGE_TOP;
    if (streq_ci(s, "bottom"))       return SWM_EDGE_BOTTOM;
    return SWM_EDGE_NONE;
}

static bool parse_widths(struct swm_config *cfg, char *val) {
    cfg->width_preset_count = 0;
    char *tok = val;
    while (tok && *tok && cfg->width_preset_count < SWM_MAX_WIDTH_PRESETS) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        char *item = trim(tok);
        tok = comma ? (comma + 1) : NULL;
        if (*item == '\0') continue;

        struct swm_width_preset p;
        if (!parse_dimension_spec(item, &p)) return false;
        cfg->width_presets[cfg->width_preset_count++] = p;
    }
    return cfg->width_preset_count > 0;
}

enum swm_action_type swm_parse_action_name(const char *name) {
    if (!name) return SWM_ACT_NONE;
    if (streq_ci(name, "focus-left"))          return SWM_ACT_FOCUS_LEFT;
    if (streq_ci(name, "focus-right"))         return SWM_ACT_FOCUS_RIGHT;
    if (streq_ci(name, "focus-up"))            return SWM_ACT_FOCUS_UP;
    if (streq_ci(name, "focus-down"))          return SWM_ACT_FOCUS_DOWN;
    if (streq_ci(name, "workspace-up"))        return SWM_ACT_WORKSPACE_UP;
    if (streq_ci(name, "workspace-down"))      return SWM_ACT_WORKSPACE_DOWN;
    if (streq_ci(name, "move-left"))           return SWM_ACT_MOVE_LEFT;
    if (streq_ci(name, "move-right"))          return SWM_ACT_MOVE_RIGHT;
    if (streq_ci(name, "move-workspace-up"))   return SWM_ACT_MOVE_WS_UP;
    if (streq_ci(name, "move-workspace-down")) return SWM_ACT_MOVE_WS_DOWN;
    if (streq_ci(name, "consume-window"))      return SWM_ACT_CONSUME_WINDOW;
    if (streq_ci(name, "expel-window"))        return SWM_ACT_EXPEL_WINDOW;
    if (streq_ci(name, "cycle-width"))         return SWM_ACT_CYCLE_WIDTH;
    if (streq_ci(name, "maximize-column") ||
        streq_ci(name, "toggle-maximize"))     return SWM_ACT_MAXIMIZE_COLUMN;
    if (streq_ci(name, "toggle-fullscreen") ||
        streq_ci(name, "fullscreen"))          return SWM_ACT_TOGGLE_FULLSCREEN;
    if (streq_ci(name, "resize-grow"))         return SWM_ACT_RESIZE_GROW;
    if (streq_ci(name, "resize-shrink"))       return SWM_ACT_RESIZE_SHRINK;
    if (streq_ci(name, "center-column"))       return SWM_ACT_CENTER_COLUMN;
    if (streq_ci(name, "toggle-floating"))     return SWM_ACT_TOGGLE_FLOATING;
    if (streq_ci(name, "toggle-sticky"))       return SWM_ACT_TOGGLE_STICKY;
    if (streq_ci(name, "toggle-scratchpad"))   return SWM_ACT_TOGGLE_SCRATCHPAD;
    if (streq_ci(name, "scratchpad-add") ||
        streq_ci(name, "scratchpad-send"))     return SWM_ACT_SCRATCHPAD_ADD;
    if (streq_ci(name, "scratchpad-next"))     return SWM_ACT_SCRATCHPAD_NEXT;
    if (streq_ci(name, "unscratchpad"))        return SWM_ACT_UNSCRATCHPAD;
    if (streq_ci(name, "toggle-overview"))     return SWM_ACT_TOGGLE_OVERVIEW;
    if (streq_ci(name, "focus-previous"))      return SWM_ACT_FOCUS_PREVIOUS;
    if (streq_ci(name, "switch-kb-layout"))    return SWM_ACT_SWITCH_KB_LAYOUT;
    if (streq_ci(name, "close"))               return SWM_ACT_CLOSE;
    if (streq_ci(name, "show-hotkeys"))        return SWM_ACT_SHOW_HOTKEYS;
    if (streq_ci(name, "reload-config"))       return SWM_ACT_RELOAD_CONFIG;
    if (streq_ci(name, "output-off"))          return SWM_ACT_OUTPUT_OFF;
    if (streq_ci(name, "output-on"))           return SWM_ACT_OUTPUT_ON;
    if (streq_ci(name, "quit"))                return SWM_ACT_QUIT;
    return SWM_ACT_NONE;
}

static bool parse_action(char *act_str, enum swm_action_type *out_act, const char **out_arg) {
    *out_arg = NULL;
    char *s = trim(act_str);
    if (*s == '\0') return false;

    char *sp = s;
    while (*sp && !isspace((unsigned char)*sp)) sp++;
    char *arg = NULL;
    if (*sp) {
        *sp = '\0';
        arg = trim(sp + 1);
        if (*arg == '\0') arg = NULL;
    }

    if (streq_ci(s, "spawn")) {
        if (!arg) return false;
        *out_act = SWM_ACT_SPAWN;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "focus-workspace")) {
        if (!arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 64) return false;
        *out_act = SWM_ACT_FOCUS_WORKSPACE;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "move-to-workspace")) {
        if (!arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 16) return false;
        *out_act = SWM_ACT_MOVE_TO_WORKSPACE;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "focus-column")) {
        if (!arg) return false;
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || idx < 0 || idx > 256) return false;
        *out_act = SWM_ACT_FOCUS_COLUMN;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "output-scale")) {
        if (!arg) return false;
        char *end = NULL;
        double sc = strtod(arg, &end);
        if (end == arg || *end != '\0' || !isfinite(sc) || sc <= 0.0) return false;
        *out_act = SWM_ACT_OUTPUT_SCALE;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "switch-output")) {
        if (arg) {
            if (strlen(arg) >= 32) return false;
            for (const char *p = arg; *p; p++) {
                if (isspace((unsigned char)*p)) return false;
            }
        }
        *out_act = SWM_ACT_SWITCH_OUTPUT;
        *out_arg = arg;
        return true;
    } else if (streq_ci(s, "focus-output")) {
        if (arg) {
            if (strlen(arg) >= 32) return false;
            for (const char *p = arg; *p; p++) {
                if (isspace((unsigned char)*p)) return false;
            }
        }
        *out_act = SWM_ACT_FOCUS_OUTPUT;
        *out_arg = arg ? arg : "next";
        return true;
    } else if (streq_ci(s, "move-to-output")) {
        if (arg) {
            if (strlen(arg) >= 32) return false;
            for (const char *p = arg; *p; p++) {
                if (isspace((unsigned char)*p)) return false;
            }
        }
        *out_act = SWM_ACT_MOVE_TO_OUTPUT;
        *out_arg = arg ? arg : "next";
        return true;
    }
    enum swm_action_type act = swm_parse_action_name(s);
    if (act != SWM_ACT_NONE) {
        *out_act = act;
        return true;
    }
    return false;
}

bool swm_config_load_file(struct swm_config *cfg, const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > (1024 * 1024)) {
        close(fd);
        return false;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return false;
    }

    struct swm_config next;
    memset(&next, 0, sizeof(next));
    next.mod_mask = SWM_MOD_ALT;
    next.mod_auto = true;
    next.backend_pref = SWM_BACKEND_AUTO;
    next.vrr_mode = SWM_VRR_AUTO;
    next.direct_scanout = true;
    next.natural_scroll = false;
    next.tap_to_click = true;
    next.accel_speed = 0.0;
    next.focus_follows_mouse = false;
    next.background_color = 0x14171Eu;
    next.focus_ring_color = 0x7FC8FFu;
    next.fg_color = 0xDCE3F0u;
    next.muted_color = 0x7A8599u;
    next.border_color = 0x2C3444u;
    next.has_fg_color = true;
    next.has_muted_color = true;
    next.has_border_color = true;
    next.repeat_rate = 35;
    next.repeat_delay = 250;
    next.output_res_auto = true;
    next.output_w = 1280;
    next.output_h = 720;
    next.output_hz = 60;
    next.output_scale = 1.0;
    next.center_mode = SWM_CENTER_ON_OVERFLOW;
    next.edge_dwell_ms = 220;
    next.gap = 12.0;
    next.corner_radius = 10.0;
    set_default_widths(&next);
    next.path = strdup(path);
    /* Auto-load optional shared suite theme (~/.config/wls/theme.conf) before user keys
     * so `wls-theme` works out of the box while explicit config colors still take precedence. */
    load_default_theme_if_present(&next);

    char line[1024];
    int lineno = 0;
    size_t total_read = 0;
    bool ok = true;

    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t raw_len = strlen(line);
        total_read += raw_len;
        if (raw_len == sizeof(line) - 1 && line[raw_len - 1] != '\n') {
            swm_log(SWM_LOG_WARN, "config",
                    "%s:%d: line exceeds %zu bytes (truncated); discarding remainder",
                    path, lineno, sizeof(line) - 1);
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
                total_read++;
                if (total_read > (1024u * 1024u)) break;
            }
        }
        if (total_read > (1024u * 1024u)) {
            swm_log(SWM_LOG_ERROR, "config", "%s: config file exceeds 1MiB read cap", path);
            ok = false;
            break;
        }
        char *s = trim(line);
        if (*s == '\0' || *s == '#') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            swm_log(SWM_LOG_ERROR, "config", "%s:%d: expected 'key = value'", path, lineno);
            ok = false;
            break;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);
        /* Strip trailing inline comments while preserving leading #RRGGBB color literals */
        for (char *p = val; *p; p++) {
            if (*p == '#') {
                if ((p == val && (p[1] == '\0' || isspace((unsigned char)p[1]))) ||
                    (p > val && isspace((unsigned char)p[-1]))) {
                    *p = '\0';
                    val = trim(val);
                    break;
                }
            }
        }

        if (streq_ci(key, "backend")) {
            if (streq_ci(val, "auto"))        next.backend_pref = SWM_BACKEND_AUTO;
            else if (streq_ci(val, "nested")) next.backend_pref = SWM_BACKEND_NESTED;
            else if (streq_ci(val, "drm"))    next.backend_pref = SWM_BACKEND_DRM;
            else {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid backend '%s' (use auto, nested, or drm)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "output")) {
            free(next.output_name);
            next.output_name = (streq_ci(val, "auto") || *val == '\0') ? NULL : strdup(val);
        } else if (streq_ci(key, "vrr")) {
            if (streq_ci(val, "auto"))     next.vrr_mode = SWM_VRR_AUTO;
            else if (streq_ci(val, "on") || streq_ci(val, "true") || streq_ci(val, "yes") || strcmp(val, "1") == 0)
                                           next.vrr_mode = SWM_VRR_ON;
            else if (streq_ci(val, "off") || streq_ci(val, "false") || streq_ci(val, "no") || strcmp(val, "0") == 0)
                                           next.vrr_mode = SWM_VRR_OFF;
            else {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid vrr '%s' (use auto, on, or off)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "direct_scanout")) {
            if (!parse_bool(val, &next.direct_scanout)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid direct_scanout '%s'", path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "natural_scroll")) {
            if (!parse_bool(val, &next.natural_scroll)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid natural_scroll '%s'", path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "tap_to_click")) {
            if (!parse_bool(val, &next.tap_to_click)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid tap_to_click '%s'", path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "accel_speed")) {
            char *end = NULL;
            double spd = strtod(val, &end);
            if (end == val || *trim(end) != '\0' || !isfinite(spd) || spd < -1.0 || spd > 1.0) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: accel_speed must be -1.0..1.0", path, lineno);
                ok = false;
                break;
            }
            next.accel_speed = spd;
        } else if (streq_ci(key, "focus_follows_mouse")) {
            if (!parse_bool(val, &next.focus_follows_mouse)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid focus_follows_mouse '%s'", path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "theme")) {
            if (*val == '\0') {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: theme requires a file path", path, lineno);
                ok = false;
                break;
            }
            if (!load_theme_file(&next, val)) {
                ok = false;
                break;
            }
        } else if (streq_ci(key, "background_color")) {
            if (!parse_hex_color(val, &next.background_color)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid background_color '%s' (use #RRGGBB)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "focus_ring_color")) {
            if (!parse_hex_color(val, &next.focus_ring_color)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid focus_ring_color '%s' (use #RRGGBB)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "xkb_layout")) {
            free(next.xkb_layout);
            next.xkb_layout = (*val == '\0') ? NULL : strdup(val);
        } else if (streq_ci(key, "xkb_variant")) {
            free(next.xkb_variant);
            next.xkb_variant = (*val == '\0') ? NULL : strdup(val);
        } else if (streq_ci(key, "xkb_options")) {
            free(next.xkb_options);
            next.xkb_options = (*val == '\0') ? NULL : strdup(val);
        } else if (streq_ci(key, "repeat_rate")) {
            char *end = NULL;
            long rate = strtol(val, &end, 10);
            if (end == val || *end != '\0') {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid repeat_rate '%s'", path, lineno, val);
                ok = false;
                break;
            }
            if (rate < 1) rate = 1;
            if (rate > 200) rate = 200;
            next.repeat_rate = (int)rate;
        } else if (streq_ci(key, "repeat_delay")) {
            char *end = NULL;
            long delay = strtol(val, &end, 10);
            if (end == val || *end != '\0') {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid repeat_delay '%s'", path, lineno, val);
                ok = false;
                break;
            }
            if (delay < 50) delay = 50;
            if (delay > 2000) delay = 2000;
            next.repeat_delay = (int)delay;
        } else if (streq_ci(key, "resolution")) {
            if (!parse_resolution(val, &next.output_res_auto,
                                  &next.output_w, &next.output_h, &next.output_hz)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid resolution '%s' (use auto, WxH, or WxH@Hz)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "output_rule")) {
            if (!parse_output_rule(&next, val)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid output_rule '%s' (use <NAME>, mode=WxH@Hz, scale=S)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "scale")) {
            char *end = NULL;
            double sc = strtod(val, &end);
            if (end == val || *trim(end) != '\0' || !isfinite(sc) || sc < 0.5 || sc > 4.0) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid scale '%s' (use 0.5..4.0)",
                        path, lineno, val);
                ok = false;
                break;
            }
            next.output_scale = sc;
        } else if (streq_ci(key, "mod")) {
            if (!parse_mod_spec(val, &next.mod_auto, &next.mod_mask)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: unknown mod '%s' (use auto, alt, super, super+ctrl, ...)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "center_mode")) {
            if (streq_ci(val, "never"))            next.center_mode = SWM_CENTER_NEVER;
            else if (streq_ci(val, "on-overflow")) next.center_mode = SWM_CENTER_ON_OVERFLOW;
            else if (streq_ci(val, "always"))      next.center_mode = SWM_CENTER_ALWAYS;
            else {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid center_mode '%s'", path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "widths")) {
            if (!parse_widths(&next, val)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid widths list", path, lineno);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "edge_dwell_ms")) {
            char *end = NULL;
            long ms = strtol(val, &end, 10);
            if (end == val || *trim(end) != '\0' || ms < 20 || ms > 5000) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: edge_dwell_ms must be 20..5000", path, lineno);
                ok = false;
                break;
            }
            next.edge_dwell_ms = (int)ms;
        } else if (streq_ci(key, "gap")) {
            char *end = NULL;
            double g = strtod(val, &end);
            if (end == val || *trim(end) != '\0' || !isfinite(g) || g < 0.0 || g > 64.0) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: gap must be 0..64", path, lineno);
                ok = false;
                break;
            }
            next.gap = g;
        } else if (streq_ci(key, "corner_radius")) {
            char *end = NULL;
            double r = strtod(val, &end);
            if (end == val || *trim(end) != '\0' || !isfinite(r) || r < 0.0 || r > 32.0) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: corner_radius must be 0..32", path, lineno);
                ok = false;
                break;
            }
            next.corner_radius = r;
        } else if (streq_ci(key, "exec") || streq_ci(key, "autostart")) {
            if (*val == '\0') {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: exec requires a command", path, lineno);
                ok = false;
                break;
            }
            if (next.autostart_count < SWM_MAX_AUTOSTART) {
                next.autostart[next.autostart_count++] = strdup(val);
            }
        } else if (streq_ci(key, "rule")) {
            if (!parse_rule(&next, val)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid rule syntax", path, lineno);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "edge")) {
            char *comma = strchr(val, ',');
            if (!comma) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: edge syntax is 'edge = <zone>, <action>'",
                        path, lineno);
                ok = false;
                break;
            }
            *comma = '\0';
            enum swm_edge_zone zone = parse_edge_zone(trim(val));
            enum swm_action_type act = SWM_ACT_NONE;
            const char *arg = NULL;
            if (zone == SWM_EDGE_NONE) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: unknown edge zone '%s'", path, lineno, val);
                ok = false;
                break;
            }
            if (!parse_action(comma + 1, &act, &arg)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid edge action '%s'",
                        path, lineno, comma + 1);
                ok = false;
                break;
            }
            add_edge_bind(&next, zone, act, arg);
        } else if (streq_ci(key, "bind")) {
            char *comma = strchr(val, ',');
            if (!comma) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: bind syntax is 'bind = <Combo>, <action>'",
                        path, lineno);
                ok = false;
                break;
            }
            *comma = '\0';
            char *combo_str = trim(val);
            char *act_str = trim(comma + 1);

            uint32_t mods = 0;
            xkb_keysym_t sym = XKB_KEY_NoSymbol;
            enum swm_action_type act = SWM_ACT_NONE;
            const char *arg = NULL;

            if (!parse_combo(&next, combo_str, &mods, &sym)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid key combo '%s'",
                        path, lineno, combo_str);
                ok = false;
                break;
            }
            if (!parse_action(act_str, &act, &arg)) {
                swm_log(SWM_LOG_ERROR, "config", "%s:%d: invalid action '%s'",
                        path, lineno, act_str);
                ok = false;
                break;
            }
            add_bind(&next, mods, sym, act, arg);
        } else {
            swm_log(SWM_LOG_ERROR, "config", "%s:%d: unknown key '%s'", path, lineno, key);
            ok = false;
            break;
        }
    }

    fclose(f);

    if (!ok) {
        swm_config_free(&next);
        return false;
    }

    swm_config_free(cfg);
    *cfg = next;
    swm_log(SWM_LOG_INFO, "config", "loaded %d binds, %d edges, %d rules from %s (%dx%d@%d scale=%.2f)",
            cfg->bind_count, cfg->edge_bind_count, cfg->rule_count, cfg->path,
            cfg->output_w, cfg->output_h, cfg->output_hz, cfg->output_scale);
    return true;
}

static bool mkdir_p(const char *dir) {
    char tmp[512];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, dir, len + 1);

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) == 0 || errno == EEXIST);
}

static bool write_default_user_config(const char *dir, const char *path) {
    if (!mkdir_p(dir)) {
        swm_log(SWM_LOG_WARN, "config", "failed to create config dir '%s': %s", dir, strerror(errno));
        return false;
    }
    FILE *f = fopen(path, "wx");
    if (!f) {
        return errno == EEXIST;
    }
    bool ok = true;
    for (size_t i = 0; i < sizeof(DEFAULT_CONFIG_PARTS) / sizeof(DEFAULT_CONFIG_PARTS[0]); i++) {
        size_t n = strlen(DEFAULT_CONFIG_PARTS[i]);
        if (fwrite(DEFAULT_CONFIG_PARTS[i], 1, n, f) != n) {
            ok = false;
            break;
        }
    }
    fclose(f);
    if (ok) {
        swm_log(SWM_LOG_INFO, "config", "created default config at %s", path);
    }
    return ok;
}

bool swm_config_validate_xkb(const struct swm_config *cfg) {
    if (!cfg) return true;
    bool has_custom = (cfg->xkb_layout && cfg->xkb_layout[0] != '\0') ||
                      (cfg->xkb_variant && cfg->xkb_variant[0] != '\0') ||
                      (cfg->xkb_options && cfg->xkb_options[0] != '\0');
    if (!has_custom) return true;

    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return false;

    struct xkb_rule_names names = { 0 };
    names.layout  = (cfg->xkb_layout  && cfg->xkb_layout[0])  ? cfg->xkb_layout  : NULL;
    names.variant = (cfg->xkb_variant && cfg->xkb_variant[0]) ? cfg->xkb_variant : NULL;
    names.options = (cfg->xkb_options && cfg->xkb_options[0]) ? cfg->xkb_options : NULL;

    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    bool valid = (km != NULL);
    if (km) xkb_keymap_unref(km);
    xkb_context_unref(ctx);
    return valid;
}

bool swm_config_resolve_default_path(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';

    const char *env_cfg = getenv("WLS_WM_CONFIG");
    if (!env_cfg || env_cfg[0] == '\0') {
        env_cfg = getenv("SCROLLWM_CONFIG");
    }
    if (env_cfg && env_cfg[0] != '\0') {
        int n = snprintf(out, cap, "%s", env_cfg);
        return n > 0 && (size_t)n < cap;
    }

    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n = 0;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(out, cap, "%s/wls-wm/config.conf", xdg);
    } else if (home && home[0] != '\0') {
        n = snprintf(out, cap, "%s/.config/wls-wm/config.conf", home);
    } else {
        return false;
    }
    return n > 0 && (size_t)n < cap;
}

bool swm_config_load_auto(struct swm_config *cfg, const char *override_path) {
    swm_config_init_defaults(cfg);

    if (override_path) {
        if (!swm_config_load_file(cfg, override_path)) {
            swm_log(SWM_LOG_WARN, "config", "failed to load '%s', keeping built-in defaults",
                    override_path);
            return false;
        }
        return true;
    }

    const char *env_cfg = getenv("WLS_WM_CONFIG");
    const char *env_name = "WLS_WM_CONFIG";
    if (!env_cfg || env_cfg[0] == '\0') {
        env_cfg = getenv("SCROLLWM_CONFIG");
        env_name = "SCROLLWM_CONFIG";
    }
    if (env_cfg && env_cfg[0] != '\0') {
        if (!swm_config_load_file(cfg, env_cfg)) {
            swm_log(SWM_LOG_WARN, "config", "failed to load %s='%s', keeping built-in defaults",
                    env_name, env_cfg);
            return false;
        }
        return true;
    }

    char dir[512];
    char path[560];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");

    if (xdg && xdg[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/wls-wm", xdg);
    } else if (home && home[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/.config/wls-wm", home);
    } else {
        dir[0] = '\0';
    }

    if (dir[0] != '\0') {
        snprintf(path, sizeof(path), "%s/config.conf", dir);
        if (access(path, R_OK) != 0) {
            write_default_user_config(dir, path);
        }
        if (access(path, R_OK) == 0 && swm_config_load_file(cfg, path)) {
            return true;
        }
    }

    load_default_theme_if_present(cfg);
    swm_log(SWM_LOG_INFO, "config", "no user config available; using built-in defaults (Mod=Alt)");
    return true;
}

bool swm_config_reload(struct swm_config *cfg) {
    if (!cfg->path) {
        swm_config_free(cfg);
        return swm_config_load_auto(cfg, NULL);
    }
    char *saved_path = strdup(cfg->path);
    if (!saved_path) return false;
    bool ok = swm_config_load_file(cfg, saved_path);
    if (!ok) {
        swm_log(SWM_LOG_WARN, "config", "reload failed; keeping previous active config");
    }
    free(saved_path);
    return ok;
}

const struct swm_keybind *swm_config_match_bind(const struct swm_config *cfg,
                                                uint32_t mods, xkb_keysym_t sym) {
    xkb_keysym_t norm = xkb_keysym_to_lower(sym);
    for (int i = 0; i < cfg->bind_count; i++) {
        uint32_t bm = cfg->binds[i].mods;
        if (bm & (uint32_t)SWM_MOD_DEFAULT) {
            bm = (bm & ~(uint32_t)SWM_MOD_DEFAULT) | cfg->mod_mask;
        }
        if (bm == mods && cfg->binds[i].sym == norm) {
            return &cfg->binds[i];
        }
    }
    return NULL;
}

const struct swm_edge_bind *swm_config_match_edge(const struct swm_config *cfg,
                                                  enum swm_edge_zone zone) {
    for (int i = 0; i < cfg->edge_bind_count; i++) {
        if (cfg->edge_binds[i].zone == zone) {
            return &cfg->edge_binds[i];
        }
    }
    return NULL;
}

const struct swm_window_rule *swm_config_match_rule(const struct swm_config *cfg,
                                                    const char *app_id, const char *title) {
    if (!cfg) return NULL;
    for (int i = 0; i < cfg->rule_count; i++) {
        const struct swm_window_rule *r = &cfg->rules[i];
        bool ok = true;
        if (r->match_app_id && !contains_ci(app_id, r->match_app_id)) ok = false;
        if (r->match_title  && !contains_ci(title, r->match_title))   ok = false;
        if (ok) return r;
    }
    return NULL;
}

const struct swm_output_rule *swm_config_match_output_rule(const struct swm_config *cfg,
                                                           const char *name) {
    if (!cfg || !name || name[0] == '\0') return NULL;
    for (int i = 0; i < cfg->output_rule_count; i++) {
        if (strcmp(cfg->output_rules[i].name, name) == 0) {
            return &cfg->output_rules[i];
        }
    }
    return NULL;
}
