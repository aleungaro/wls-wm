#include "server.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *DEFAULT_CONFIG_TEXT =
    "# scrollwm shortcut configuration\n"
    "# Lookup order:\n"
    "#   1. --config <path> (or -c <path>)\n"
    "#   2. $SCROLLWM_CONFIG\n"
    "#   3. $XDG_CONFIG_HOME/scrollwm/config.conf (default: ~/.config/scrollwm/config.conf)\n"
    "#\n"
    "# Modifiers: Mod (resolves to 'mod' below), Alt, Super, Shift, Ctrl\n"
    "# Actions:\n"
    "#   spawn <command...>\n"
    "#   focus-left | focus-right\n"
    "#   move-left  | move-right\n"
    "#   cycle-width\n"
    "#   close\n"
    "#   show-hotkeys\n"
    "#   reload-config\n"
    "#   quit\n"
    "\n"
    "# Use 'alt' when running nested inside niri/sway/hyprland, 'super' on bare-metal TTY.\n"
    "mod = alt\n"
    "\n"
    "bind = Mod+Return,        spawn alacritty\n"
    "bind = Mod+h,             focus-left\n"
    "bind = Mod+Left,          focus-left\n"
    "bind = Mod+l,             focus-right\n"
    "bind = Mod+Right,         focus-right\n"
    "bind = Mod+Shift+h,       move-left\n"
    "bind = Mod+Shift+Left,    move-left\n"
    "bind = Mod+Shift+l,       move-right\n"
    "bind = Mod+Shift+Right,   move-right\n"
    "bind = Mod+r,             cycle-width\n"
    "bind = Mod+q,             close\n"
    "bind = Mod+F1,            show-hotkeys\n"
    "bind = Mod+Shift+question, show-hotkeys\n"
    "bind = Mod+Shift+r,       reload-config\n"
    "bind = Mod+Shift+e,       quit\n";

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

static void add_bind(struct swm_config *cfg, uint32_t mods, xkb_keysym_t sym,
                     enum swm_action_type action, const char *arg) {
    if (cfg->bind_count >= SWM_MAX_BINDS) {
        return;
    }
    struct swm_keybind *b = &cfg->binds[cfg->bind_count++];
    b->mods = mods;
    b->sym = xkb_keysym_to_lower(sym);
    b->action = action;
    b->arg = arg ? strdup(arg) : NULL;
}

void swm_config_free(struct swm_config *cfg) {
    if (!cfg) return;
    for (int i = 0; i < cfg->bind_count; i++) {
        free(cfg->binds[i].arg);
        cfg->binds[i].arg = NULL;
    }
    cfg->bind_count = 0;
    free(cfg->path);
    cfg->path = NULL;
}

void swm_config_init_defaults(struct swm_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mod_mask = SWM_MOD_ALT; /* Safe default in nested mode (avoids host WM Super grab) */

    uint32_t m = cfg->mod_mask;
    add_bind(cfg, m,                XKB_KEY_Return, SWM_ACT_SPAWN,         "alacritty");
    add_bind(cfg, m,                XKB_KEY_h,      SWM_ACT_FOCUS_LEFT,    NULL);
    add_bind(cfg, m,                XKB_KEY_Left,   SWM_ACT_FOCUS_LEFT,    NULL);
    add_bind(cfg, m,                XKB_KEY_l,      SWM_ACT_FOCUS_RIGHT,   NULL);
    add_bind(cfg, m,                XKB_KEY_Right,  SWM_ACT_FOCUS_RIGHT,   NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_h,     SWM_ACT_MOVE_LEFT,     NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_Left,  SWM_ACT_MOVE_LEFT,     NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_l,     SWM_ACT_MOVE_RIGHT,    NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_Right, SWM_ACT_MOVE_RIGHT,    NULL);
    add_bind(cfg, m,                XKB_KEY_r,        SWM_ACT_CYCLE_WIDTH,   NULL);
    add_bind(cfg, m,                XKB_KEY_q,        SWM_ACT_CLOSE,         NULL);
    add_bind(cfg, m,                XKB_KEY_F1,       SWM_ACT_SHOW_HOTKEYS,  NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_question, SWM_ACT_SHOW_HOTKEYS, NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_r,       SWM_ACT_RELOAD_CONFIG, NULL);
    add_bind(cfg, m | SWM_MOD_SHIFT, XKB_KEY_e,       SWM_ACT_QUIT,          NULL);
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
            mods |= cfg->mod_mask;
        } else if (streq_ci(part, "Alt") || streq_ci(part, "Mod1")) {
            mods |= SWM_MOD_ALT;
        } else if (streq_ci(part, "Super") || streq_ci(part, "Logo") || streq_ci(part, "Mod4")) {
            mods |= SWM_MOD_SUPER;
        } else if (streq_ci(part, "Shift")) {
            mods |= SWM_MOD_SHIFT;
        } else if (streq_ci(part, "Ctrl") || streq_ci(part, "Control")) {
            mods |= SWM_MOD_CTRL;
        } else {
            if (sym != XKB_KEY_NoSymbol) {
                return false; /* Multiple non-modifier keys in one combo */
            }
            sym = xkb_keysym_from_name(part, XKB_KEYSYM_CASE_INSENSITIVE);
            if (sym == XKB_KEY_NoSymbol) {
                return false;
            }
        }
    }

    if (sym == XKB_KEY_NoSymbol) {
        return false;
    }
    *out_mods = mods;
    *out_sym = xkb_keysym_to_lower(sym);
    return true;
}

static bool parse_action(char *act_str, enum swm_action_type *out_act, const char **out_arg) {
    *out_arg = NULL;
    char *s = trim(act_str);
    if (*s == '\0') return false;

    /* Split first word (action name) from optional arguments */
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
    } else if (streq_ci(s, "focus-left")) {
        *out_act = SWM_ACT_FOCUS_LEFT;
        return true;
    } else if (streq_ci(s, "focus-right")) {
        *out_act = SWM_ACT_FOCUS_RIGHT;
        return true;
    } else if (streq_ci(s, "move-left")) {
        *out_act = SWM_ACT_MOVE_LEFT;
        return true;
    } else if (streq_ci(s, "move-right")) {
        *out_act = SWM_ACT_MOVE_RIGHT;
        return true;
    } else if (streq_ci(s, "cycle-width")) {
        *out_act = SWM_ACT_CYCLE_WIDTH;
        return true;
    } else if (streq_ci(s, "close")) {
        *out_act = SWM_ACT_CLOSE;
        return true;
    } else if (streq_ci(s, "show-hotkeys")) {
        *out_act = SWM_ACT_SHOW_HOTKEYS;
        return true;
    } else if (streq_ci(s, "reload-config")) {
        *out_act = SWM_ACT_RELOAD_CONFIG;
        return true;
    } else if (streq_ci(s, "quit")) {
        *out_act = SWM_ACT_QUIT;
        return true;
    }
    return false;
}

bool swm_config_load_file(struct swm_config *cfg, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }

    struct swm_config next;
    memset(&next, 0, sizeof(next));
    next.mod_mask = SWM_MOD_ALT;
    next.path = strdup(path);

    char line[1024];
    int lineno = 0;
    bool ok = true;

    while (fgets(line, sizeof(line), f)) {
        lineno++;
        /* Strip comments (# ...) */
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';

        char *s = trim(line);
        if (*s == '\0') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "[config] %s:%d: expected 'key = value'\n", path, lineno);
            ok = false;
            break;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (streq_ci(key, "mod")) {
            if (streq_ci(val, "alt") || streq_ci(val, "mod1")) {
                next.mod_mask = SWM_MOD_ALT;
            } else if (streq_ci(val, "super") || streq_ci(val, "logo") || streq_ci(val, "mod4")) {
                next.mod_mask = SWM_MOD_SUPER;
            } else {
                fprintf(stderr, "[config] %s:%d: unknown mod '%s' (use alt or super)\n",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "bind")) {
            char *comma = strchr(val, ',');
            if (!comma) {
                fprintf(stderr, "[config] %s:%d: bind syntax is 'bind = <Combo>, <action>'\n",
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
                fprintf(stderr, "[config] %s:%d: invalid key combo '%s'\n",
                        path, lineno, combo_str);
                ok = false;
                break;
            }
            if (!parse_action(act_str, &act, &arg)) {
                fprintf(stderr, "[config] %s:%d: invalid action '%s'\n",
                        path, lineno, act_str);
                ok = false;
                break;
            }
            add_bind(&next, mods, sym, act, arg);
        } else {
            fprintf(stderr, "[config] %s:%d: unknown key '%s'\n", path, lineno, key);
            ok = false;
            break;
        }
    }

    fclose(f);

    if (!ok) {
        swm_config_free(&next);
        return false;
    }

    /* Transactional swap: only replace active config after full validation */
    swm_config_free(cfg);
    *cfg = next;
    fprintf(stderr, "[config] loaded %d keybindings from %s (Mod=%s)\n",
            cfg->bind_count, cfg->path,
            (cfg->mod_mask == SWM_MOD_SUPER) ? "Super" : "Alt");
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
        fprintf(stderr, "[config] failed to create config dir '%s': %s\n", dir, strerror(errno));
        return false;
    }
    FILE *f = fopen(path, "wx"); /* O_EXCL: never overwrite existing file */
    if (!f) {
        return errno == EEXIST;
    }
    size_t n = strlen(DEFAULT_CONFIG_TEXT);
    bool ok = (fwrite(DEFAULT_CONFIG_TEXT, 1, n, f) == n);
    fclose(f);
    if (ok) {
        fprintf(stderr, "[config] created default config at %s\n", path);
    }
    return ok;
}

bool swm_config_load_auto(struct swm_config *cfg, const char *override_path) {
    swm_config_init_defaults(cfg);

    /* 1. CLI --config / -c */
    if (override_path) {
        if (!swm_config_load_file(cfg, override_path)) {
            fprintf(stderr, "[config] failed to load '%s', keeping built-in defaults\n",
                    override_path);
            return false;
        }
        return true;
    }

    /* 2. $SCROLLWM_CONFIG environment variable (mirrors NIRI_CONFIG) */
    const char *env_cfg = getenv("SCROLLWM_CONFIG");
    if (env_cfg && env_cfg[0] != '\0') {
        if (!swm_config_load_file(cfg, env_cfg)) {
            fprintf(stderr, "[config] failed to load SCROLLWM_CONFIG='%s', keeping built-in defaults\n",
                    env_cfg);
            return false;
        }
        return true;
    }

    /* 3. XDG Base Directory: $XDG_CONFIG_HOME/scrollwm/config.conf or ~/.config/scrollwm/config.conf */
    char dir[512];
    char path[560];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");

    if (xdg && xdg[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/scrollwm", xdg);
    } else if (home && home[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/.config/scrollwm", home);
    } else {
        dir[0] = '\0';
    }

    if (dir[0] != '\0') {
        snprintf(path, sizeof(path), "%s/config.conf", dir);
        if (access(path, R_OK) != 0) {
            /* Auto-bootstrap default config on first run (like niri) */
            write_default_user_config(dir, path);
        }
        if (access(path, R_OK) == 0 && swm_config_load_file(cfg, path)) {
            return true;
        }
    }

    /* Do not auto-load ./config.conf from arbitrary CWDs (security); use -c explicitly */
    fprintf(stderr, "[config] no user config available; using built-in defaults (Mod=Alt)\n");
    return true;
}

bool swm_config_reload(struct swm_config *cfg) {
    if (!cfg->path) {
        return swm_config_load_auto(cfg, NULL);
    }
    char *saved_path = strdup(cfg->path);
    bool ok = swm_config_load_file(cfg, saved_path);
    if (!ok) {
        fprintf(stderr, "[config] reload failed; keeping previous active config\n");
    }
    free(saved_path);
    return ok;
}

const struct swm_keybind *swm_config_match_bind(const struct swm_config *cfg,
                                                uint32_t mods, xkb_keysym_t sym) {
    xkb_keysym_t norm = xkb_keysym_to_lower(sym);
    for (int i = 0; i < cfg->bind_count; i++) {
        if (cfg->binds[i].mods == mods && cfg->binds[i].sym == norm) {
            return &cfg->binds[i];
        }
    }
    return NULL;
}
