#include "server.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Compact 8x8 monochrome bitmap font for printable ASCII (0x20..0x7E).
 * Bit 7 (0x80) is the leftmost pixel of each 8-pixel row.
 * Zero external font dependencies (no FreeType/Fontconfig/Cairo/Pango).
 */
static const uint8_t FONT8X8[95][8] = {
    /* 0x20 ' ' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x21 '!' */ {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    /* 0x22 '"' */ {0x6C,0x6C,0x48,0x00,0x00,0x00,0x00,0x00},
    /* 0x23 '#' */ {0x36,0x7F,0x36,0x36,0x7F,0x36,0x00,0x00},
    /* 0x24 '$' */ {0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00},
    /* 0x25 '%' */ {0x62,0x64,0x08,0x10,0x26,0x46,0x00,0x00},
    /* 0x26 '&' */ {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00},
    /* 0x27 ''' */ {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00},
    /* 0x28 '(' */ {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00},
    /* 0x29 ')' */ {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00},
    /* 0x2A '*' */ {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},
    /* 0x2B '+' */ {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00},
    /* 0x2C ',' */ {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30},
    /* 0x2D '-' */ {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00},
    /* 0x2E '.' */ {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00},
    /* 0x2F '/' */ {0x02,0x06,0x0C,0x18,0x30,0x60,0x40,0x00},
    /* 0x30 '0' */ {0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0x00},
    /* 0x31 '1' */ {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00},
    /* 0x32 '2' */ {0x3C,0x66,0x06,0x1C,0x30,0x60,0x7E,0x00},
    /* 0x33 '3' */ {0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0x00},
    /* 0x34 '4' */ {0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0x00},
    /* 0x35 '5' */ {0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0x00},
    /* 0x36 '6' */ {0x1C,0x30,0x60,0x7C,0x66,0x66,0x3C,0x00},
    /* 0x37 '7' */ {0x7E,0x66,0x0C,0x18,0x18,0x18,0x18,0x00},
    /* 0x38 '8' */ {0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0x00},
    /* 0x39 '9' */ {0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00},
    /* 0x3A ':' */ {0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00},
    /* 0x3B ';' */ {0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00},
    /* 0x3C '<' */ {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00},
    /* 0x3D '=' */ {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00},
    /* 0x3E '>' */ {0x30,0x18,0x0C,0x06,0x0C,0x18,0x30,0x00},
    /* 0x3F '?' */ {0x3C,0x66,0x06,0x1C,0x18,0x00,0x18,0x00},
    /* 0x40 '@' */ {0x3C,0x66,0x6E,0x6E,0x60,0x62,0x3C,0x00},
    /* 0x41 'A' */ {0x18,0x3C,0x66,0x66,0x7E,0x66,0x66,0x00},
    /* 0x42 'B' */ {0x7C,0x66,0x66,0x7C,0x66,0x66,0x7C,0x00},
    /* 0x43 'C' */ {0x3C,0x66,0x60,0x60,0x60,0x66,0x3C,0x00},
    /* 0x44 'D' */ {0x78,0x6C,0x66,0x66,0x66,0x6C,0x78,0x00},
    /* 0x45 'E' */ {0x7E,0x60,0x60,0x7C,0x60,0x60,0x7E,0x00},
    /* 0x46 'F' */ {0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x00},
    /* 0x47 'G' */ {0x3C,0x66,0x60,0x6E,0x66,0x66,0x3E,0x00},
    /* 0x48 'H' */ {0x66,0x66,0x66,0x7E,0x66,0x66,0x66,0x00},
    /* 0x49 'I' */ {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00},
    /* 0x4A 'J' */ {0x1E,0x0C,0x0C,0x0C,0x6C,0x6C,0x38,0x00},
    /* 0x4B 'K' */ {0x66,0x6C,0x78,0x70,0x78,0x6C,0x66,0x00},
    /* 0x4C 'L' */ {0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00},
    /* 0x4D 'M' */ {0x63,0x77,0x7F,0x6B,0x63,0x63,0x63,0x00},
    /* 0x4E 'N' */ {0x66,0x76,0x7E,0x7E,0x6E,0x66,0x66,0x00},
    /* 0x4F 'O' */ {0x3C,0x66,0x66,0x66,0x66,0x66,0x3C,0x00},
    /* 0x50 'P' */ {0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x00},
    /* 0x51 'Q' */ {0x3C,0x66,0x66,0x66,0x6A,0x6C,0x36,0x00},
    /* 0x52 'R' */ {0x7C,0x66,0x66,0x7C,0x6C,0x66,0x66,0x00},
    /* 0x53 'S' */ {0x3C,0x66,0x60,0x3C,0x06,0x66,0x3C,0x00},
    /* 0x54 'T' */ {0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00},
    /* 0x55 'U' */ {0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00},
    /* 0x56 'V' */ {0x66,0x66,0x66,0x66,0x66,0x3C,0x18,0x00},
    /* 0x57 'W' */ {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    /* 0x58 'X' */ {0x66,0x66,0x3C,0x18,0x3C,0x66,0x66,0x00},
    /* 0x59 'Y' */ {0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00},
    /* 0x5A 'Z' */ {0x7E,0x06,0x0C,0x18,0x30,0x60,0x7E,0x00},
    /* 0x5B '[' */ {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00},
    /* 0x5C '\' */ {0x40,0x60,0x30,0x18,0x0C,0x06,0x02,0x00},
    /* 0x5D ']' */ {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00},
    /* 0x5E '^' */ {0x18,0x3C,0x66,0x00,0x00,0x00,0x00,0x00},
    /* 0x5F '_' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x7E,0x00},
    /* 0x60 '`' */ {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00},
    /* 0x61 'a' */ {0x00,0x00,0x3C,0x06,0x3E,0x66,0x3E,0x00},
    /* 0x62 'b' */ {0x60,0x60,0x7C,0x66,0x66,0x66,0x7C,0x00},
    /* 0x63 'c' */ {0x00,0x00,0x3C,0x66,0x60,0x66,0x3C,0x00},
    /* 0x64 'd' */ {0x06,0x06,0x3E,0x66,0x66,0x66,0x3E,0x00},
    /* 0x65 'e' */ {0x00,0x00,0x3C,0x66,0x7E,0x60,0x3C,0x00},
    /* 0x66 'f' */ {0x1C,0x30,0x7C,0x30,0x30,0x30,0x30,0x00},
    /* 0x67 'g' */ {0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x3C},
    /* 0x68 'h' */ {0x60,0x60,0x7C,0x66,0x66,0x66,0x66,0x00},
    /* 0x69 'i' */ {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00},
    /* 0x6A 'j' */ {0x0C,0x00,0x1C,0x0C,0x0C,0x0C,0x6C,0x38},
    /* 0x6B 'k' */ {0x60,0x60,0x66,0x6C,0x78,0x6C,0x66,0x00},
    /* 0x6C 'l' */ {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00},
    /* 0x6D 'm' */ {0x00,0x00,0x66,0x7F,0x7F,0x6B,0x63,0x00},
    /* 0x6E 'n' */ {0x00,0x00,0x7C,0x66,0x66,0x66,0x66,0x00},
    /* 0x6F 'o' */ {0x00,0x00,0x3C,0x66,0x66,0x66,0x3C,0x00},
    /* 0x70 'p' */ {0x00,0x00,0x7C,0x66,0x66,0x7C,0x60,0x60},
    /* 0x71 'q' */ {0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x06},
    /* 0x72 'r' */ {0x00,0x00,0x7C,0x66,0x60,0x60,0x60,0x00},
    /* 0x73 's' */ {0x00,0x00,0x3E,0x60,0x3C,0x06,0x7C,0x00},
    /* 0x74 't' */ {0x30,0x30,0x7C,0x30,0x30,0x30,0x1C,0x00},
    /* 0x75 'u' */ {0x00,0x00,0x66,0x66,0x66,0x66,0x3E,0x00},
    /* 0x76 'v' */ {0x00,0x00,0x66,0x66,0x66,0x3C,0x18,0x00},
    /* 0x77 'w' */ {0x00,0x00,0x63,0x6B,0x7F,0x3E,0x36,0x00},
    /* 0x78 'x' */ {0x00,0x00,0x66,0x3C,0x18,0x3C,0x66,0x00},
    /* 0x79 'y' */ {0x00,0x00,0x66,0x66,0x66,0x3E,0x06,0x3C},
    /* 0x7A 'z' */ {0x00,0x00,0x7E,0x0C,0x18,0x30,0x7E,0x00},
    /* 0x7B '{' */ {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00},
    /* 0x7C '|' */ {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},
    /* 0x7D '}' */ {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00},
    /* 0x7E '~' */ {0x36,0x6C,0x00,0x00,0x00,0x00,0x00,0x00},
};

/* Pack BGRA8888 (little-endian uint32_t -> B,G,R,A in memory for VK_FORMAT_B8G8R8A8_UNORM) */
static inline uint32_t bgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void fill_rect(uint32_t *buf, int bw, int bh, int x, int y, int w, int h, uint32_t col) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > bw ? bw : x + w;
    int y1 = y + h > bh ? bh : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = buf + py * bw;
        for (int px = x0; px < x1; px++) {
            row[px] = col;
        }
    }
}

static void draw_text(uint32_t *buf, int bw, int bh, int x, int y,
                      int scale, uint32_t col, const char *str) {
    int cx = x;
    for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
        unsigned char c = *p;
        if (c >= 0x20 && c <= 0x7E) {
            const uint8_t *glyph = FONT8X8[c - 0x20];
            for (int row = 0; row < 8; row++) {
                uint8_t bits = glyph[row];
                if (!bits) continue;
                for (int col_i = 0; col_i < 8; col_i++) {
                    if (bits & (0x80u >> col_i)) {
                        fill_rect(buf, bw, bh,
                                  cx + col_i * scale, y + row * scale,
                                  scale, scale, col);
                    }
                }
            }
        }
        cx += 8 * scale;
    }
}

static size_t append_str(char *buf, size_t sz, size_t pos, const char *s) {
    if (pos + 1 >= sz) return pos;
    int n = snprintf(buf + pos, sz - pos, "%s", s);
    if (n < 0) return pos;
    size_t next = pos + (size_t)n;
    return next < sz ? next : (sz - 1);
}

static void format_spawn_label(const char *cmd, char *out, size_t sz) {
    if (!cmd || cmd[0] == '\0') {
        snprintf(out, sz, "spawn");
        return;
    }
    if (strstr(cmd, "fuzzel") && (strstr(cmd, "wmenu") || strstr(cmd, "rofi"))) {
        snprintf(out, sz, "app launcher");
        return;
    }
    if (strstr(cmd, "default-web-browser") || strstr(cmd, "xdg-open")) {
        snprintf(out, sz, "web browser");
        return;
    }
    if (strstr(cmd, "wls-window-switcher")) {
        snprintf(out, sz, "window switcher");
        return;
    }
    if (strstr(cmd, "swaylock")) {
        snprintf(out, sz, "lock screen");
        return;
    }
    if (strstr(cmd, "wpctl set-volume")) {
        snprintf(out, sz, strstr(cmd, "%-") ? "volume down" : "volume up");
        return;
    }
    if (strstr(cmd, "wpctl set-mute")) {
        snprintf(out, sz, strstr(cmd, "SOURCE") ? "toggle mic mute" : "toggle audio mute");
        return;
    }
    if (strstr(cmd, "brightnessctl")) {
        snprintf(out, sz, strstr(cmd, "%-") ? "brightness down" : "brightness up");
        return;
    }
    if (strstr(cmd, "grim")) {
        snprintf(out, sz, strstr(cmd, "slurp") ? "screenshot region" : "screenshot output");
        return;
    }
    char full[48];
    snprintf(full, sizeof(full), "spawn %s", cmd);
    const size_t max_chars = 24;
    if (strlen(full) > max_chars) {
        full[max_chars - 3] = '.';
        full[max_chars - 2] = '.';
        full[max_chars - 1] = '.';
        full[max_chars] = '\0';
    }
    snprintf(out, sz, "%s", full);
}

static int parse_ws_one_based(const char *arg) {
    if (!arg || arg[0] == '\0') return 1;
    char *end = NULL;
    long idx = strtol(arg, &end, 10);
    if (end == arg || idx < 0) return 1;
    return (int)idx + 1;
}

void swm_overlay_format_bind(const struct swm_keybind *b, char *key_buf, size_t key_sz,
                             char *act_buf, size_t act_sz) {
    if (key_sz == 0 || act_sz == 0) return;
    key_buf[0] = '\0';
    size_t pos = 0;

    if (b->mods & SWM_MOD_DEFAULT) pos = append_str(key_buf, key_sz, pos, "Mod+");
    if (b->mods & SWM_MOD_SUPER) pos = append_str(key_buf, key_sz, pos, "Super+");
    if (b->mods & SWM_MOD_ALT)   pos = append_str(key_buf, key_sz, pos, "Alt+");
    if (b->mods & SWM_MOD_CTRL)  pos = append_str(key_buf, key_sz, pos, "Ctrl+");
    if (b->mods & SWM_MOD_SHIFT) pos = append_str(key_buf, key_sz, pos, "Shift+");

    char kname[32];
    if (b->sym == XKB_KEY_question) {
        snprintf(kname, sizeof(kname), "?");
    } else if (b->sym == XKB_KEY_bracketleft) {
        snprintf(kname, sizeof(kname), "[");
    } else if (b->sym == XKB_KEY_bracketright) {
        snprintf(kname, sizeof(kname), "]");
    } else if (b->sym == XKB_KEY_XF86AudioRaiseVolume) {
        snprintf(kname, sizeof(kname), "VolUp");
    } else if (b->sym == XKB_KEY_XF86AudioLowerVolume) {
        snprintf(kname, sizeof(kname), "VolDown");
    } else if (b->sym == XKB_KEY_XF86AudioMute) {
        snprintf(kname, sizeof(kname), "Mute");
    } else if (b->sym == XKB_KEY_XF86AudioMicMute) {
        snprintf(kname, sizeof(kname), "MicMute");
    } else if (b->sym == XKB_KEY_XF86MonBrightnessUp) {
        snprintf(kname, sizeof(kname), "BrightUp");
    } else if (b->sym == XKB_KEY_XF86MonBrightnessDown) {
        snprintf(kname, sizeof(kname), "BrightDown");
    } else if (xkb_keysym_get_name(b->sym, kname, sizeof(kname)) > 0) {
        /* Uppercase single letters for readability (h -> H) */
        if (strlen(kname) == 1 && isalpha((unsigned char)kname[0])) {
            kname[0] = (char)toupper((unsigned char)kname[0]);
        }
    } else {
        snprintf(kname, sizeof(kname), "0x%x", (unsigned)b->sym);
    }
    append_str(key_buf, key_sz, pos, kname);

    switch (b->action) {
    case SWM_ACT_SPAWN:
        format_spawn_label(b->arg, act_buf, act_sz);
        break;
    case SWM_ACT_FOCUS_LEFT:      snprintf(act_buf, act_sz, "focus left column"); break;
    case SWM_ACT_FOCUS_RIGHT:     snprintf(act_buf, act_sz, "focus right column"); break;
    case SWM_ACT_FOCUS_UP:        snprintf(act_buf, act_sz, "focus up / prev ws"); break;
    case SWM_ACT_FOCUS_DOWN:      snprintf(act_buf, act_sz, "focus down / next ws"); break;
    case SWM_ACT_WORKSPACE_UP:      snprintf(act_buf, act_sz, "switch workspace up"); break;
    case SWM_ACT_WORKSPACE_DOWN:    snprintf(act_buf, act_sz, "switch workspace down"); break;
    case SWM_ACT_FOCUS_WORKSPACE:
        snprintf(act_buf, act_sz, "focus workspace %d", parse_ws_one_based(b->arg));
        break;
    case SWM_ACT_FOCUS_COLUMN:
        snprintf(act_buf, act_sz, "focus column %s", b->arg ? b->arg : "0");
        break;
    case SWM_ACT_MOVE_LEFT:         snprintf(act_buf, act_sz, "move column left"); break;
    case SWM_ACT_MOVE_RIGHT:        snprintf(act_buf, act_sz, "move column right"); break;
    case SWM_ACT_MOVE_WS_UP:        snprintf(act_buf, act_sz, "throw window ws up"); break;
    case SWM_ACT_MOVE_WS_DOWN:      snprintf(act_buf, act_sz, "throw window ws down"); break;
    case SWM_ACT_MOVE_TO_WORKSPACE:
        snprintf(act_buf, act_sz, "move to workspace %d", parse_ws_one_based(b->arg));
        break;
    case SWM_ACT_CONSUME_WINDOW:  snprintf(act_buf, act_sz, "stack window into col"); break;
    case SWM_ACT_EXPEL_WINDOW:    snprintf(act_buf, act_sz, "expel window to col"); break;
    case SWM_ACT_CYCLE_WIDTH:       snprintf(act_buf, act_sz, "cycle column width"); break;
    case SWM_ACT_MAXIMIZE_COLUMN:   snprintf(act_buf, act_sz, "maximize / restore"); break;
    case SWM_ACT_TOGGLE_FULLSCREEN: snprintf(act_buf, act_sz, "toggle fullscreen"); break;
    case SWM_ACT_RESIZE_GROW:       snprintf(act_buf, act_sz, "grow window size"); break;
    case SWM_ACT_RESIZE_SHRINK:     snprintf(act_buf, act_sz, "shrink window size"); break;
    case SWM_ACT_CENTER_COLUMN:     snprintf(act_buf, act_sz, "center column"); break;
    case SWM_ACT_TOGGLE_FLOATING:   snprintf(act_buf, act_sz, "toggle floating"); break;
    case SWM_ACT_TOGGLE_STICKY:     snprintf(act_buf, act_sz, "toggle sticky PiP"); break;
    case SWM_ACT_TOGGLE_SCRATCHPAD: snprintf(act_buf, act_sz, "toggle scratchpad"); break;
    case SWM_ACT_SCRATCHPAD_ADD:    snprintf(act_buf, act_sz, "add to scratchpad"); break;
    case SWM_ACT_SCRATCHPAD_NEXT:   snprintf(act_buf, act_sz, "cycle scratchpad"); break;
    case SWM_ACT_UNSCRATCHPAD:      snprintf(act_buf, act_sz, "remove scratchpad"); break;
    case SWM_ACT_TOGGLE_OVERVIEW:   snprintf(act_buf, act_sz, "toggle overview"); break;
    case SWM_ACT_FOCUS_PREVIOUS:    snprintf(act_buf, act_sz, "focus previous window"); break;
    case SWM_ACT_SWITCH_KB_LAYOUT:  snprintf(act_buf, act_sz, "switch keyboard layout"); break;
    case SWM_ACT_CLOSE:             snprintf(act_buf, act_sz, "close window"); break;
    case SWM_ACT_SHOW_HOTKEYS:    snprintf(act_buf, act_sz, "show help overlay"); break;
    case SWM_ACT_RELOAD_CONFIG:   snprintf(act_buf, act_sz, "reload config.conf"); break;
    case SWM_ACT_OUTPUT_OFF:      snprintf(act_buf, act_sz, "display off (DPMS)"); break;
    case SWM_ACT_OUTPUT_ON:       snprintf(act_buf, act_sz, "display on (DPMS)"); break;
    case SWM_ACT_OUTPUT_SCALE:
        snprintf(act_buf, act_sz, "output scale %s", b->arg ? b->arg : "");
        break;
    case SWM_ACT_SWITCH_OUTPUT:
        if (b->arg && b->arg[0] != '\0') {
            snprintf(act_buf, act_sz, "switch output %s", b->arg);
        } else {
            snprintf(act_buf, act_sz, "cycle DRM output");
        }
        break;
    case SWM_ACT_FOCUS_OUTPUT:
        snprintf(act_buf, act_sz, "focus output %s", (b->arg && b->arg[0]) ? b->arg : "next");
        break;
    case SWM_ACT_MOVE_TO_OUTPUT:
        snprintf(act_buf, act_sz, "move to output %s", (b->arg && b->arg[0]) ? b->arg : "next");
        break;
    case SWM_ACT_QUIT:            snprintf(act_buf, act_sz, "quit wls-wm"); break;
    default:                      snprintf(act_buf, act_sz, "(none)"); break;
    }
}

void swm_overlay_rebuild(struct swm_server *s) {
    if (!s || !s->vk) return;

    const struct swm_config *cfg = &s->config;
    int total = cfg->bind_count;
    if (total > SWM_MAX_BINDS) total = SWM_MAX_BINDS;
    int cols = (total > 24) ? 2 : 1;
    int rows = (cols == 2) ? (total + 1) / 2 : total;

    int max_key_chars = 10;
    int max_act_chars = 20;
    char keys[SWM_MAX_BINDS][48];
    char acts[SWM_MAX_BINDS][64];

    for (int i = 0; i < total; i++) {
        swm_overlay_format_bind(&cfg->binds[i], keys[i], sizeof(keys[i]),
                                acts[i], sizeof(acts[i]));
        int kl = (int)strlen(keys[i]);
        int al = (int)strlen(acts[i]);
        if (kl > 18) { keys[i][18] = '\0'; kl = 18; }
        if (al > 26) {
            acts[i][23] = '.'; acts[i][24] = '.'; acts[i][25] = '.'; acts[i][26] = '\0';
            al = 26;
        }
        if (kl > max_key_chars) max_key_chars = kl;
        if (al > max_act_chars) max_act_chars = al;
    }

    /* Choose scale=2 when compact enough (<= 960px), else crisp scale=1 so the overlay
     * stays <= ~960px wide and never squishes on 720p/1080p/HiDPI displays. */
    int scale = 2;
    int char_w = 8 * scale;
    int pad_x = 24;
    int pad_y = 20;
    int header_h = 46;
    int row_h = 24;
    int footer_h = 34;
    int col_gap = 28;
    int key_col_w = max_key_chars * char_w + 16;
    int act_col_w = max_act_chars * char_w;
    int pane_w = key_col_w + 16 + act_col_w;
    int w = pad_x * 2 + pane_w * cols + (cols > 1 ? col_gap : 0);
    if (w > 960) {
        scale = 1;
        char_w = 8;
        pad_x = 22;
        pad_y = 18;
        header_h = 38;
        row_h = 18;
        footer_h = 28;
        col_gap = 24;
        key_col_w = max_key_chars * char_w + 12;
        act_col_w = max_act_chars * char_w;
        pane_w = key_col_w + 12 + act_col_w;
        w = pad_x * 2 + pane_w * cols + (cols > 1 ? col_gap : 0);
        if (w > 960) w = 960;
    }
    if (w < 600) w = 600;
    int h = pad_y * 2 + header_h + rows * row_h + footer_h;

    uint32_t *pixels = malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    if (!pixels) return;

    uint32_t bgc = cfg->background_color;
    uint32_t fgc = cfg->has_fg_color ? cfg->fg_color : 0xDCE3F0u;
    uint32_t acc = cfg->focus_ring_color;
    uint32_t mut = cfg->has_muted_color ? cfg->muted_color : 0x7A8599u;
    uint32_t brd = cfg->has_border_color ? cfg->border_color : 0x2C3444u;
    uint32_t bg_r = (bgc >> 16) & 0xFFu;
    uint32_t bg_g = (bgc >>  8) & 0xFFu;
    uint32_t bg_b =  bgc        & 0xFFu;
    uint32_t bg_lum = (bg_r * 299u + bg_g * 587u + bg_b * 114u) / 1000u;
    uint8_t pr, pg, pb;
    if (bg_lum >= 128u) {
        /* Light theme: darken key pill for crisp contrast against light background */
        pr = (uint8_t)(bg_r > 20u ? bg_r - 20u : 0u);
        pg = (uint8_t)(bg_g > 18u ? bg_g - 18u : 0u);
        pb = (uint8_t)(bg_b > 14u ? bg_b - 14u : 0u);
    } else {
        pr = (uint8_t)(bg_r + 14u < 255u ? bg_r + 14u : 255u);
        pg = (uint8_t)(bg_g + 18u < 255u ? bg_g + 18u : 255u);
        pb = (uint8_t)(bg_b + 24u < 255u ? bg_b + 24u : 255u);
    }
    const uint32_t col_bg    = bgra((uint8_t)bg_r, (uint8_t)bg_g, (uint8_t)bg_b, 245);
    const uint32_t col_div   = bgra((uint8_t)((brd >> 16) & 0xFFu), (uint8_t)((brd >> 8) & 0xFFu), (uint8_t)(brd & 0xFFu), 255);
    const uint32_t col_pill  = bgra(pr, pg, pb, 255);
    const uint32_t col_title = bgra((uint8_t)((fgc >> 16) & 0xFFu), (uint8_t)((fgc >> 8) & 0xFFu), (uint8_t)(fgc & 0xFFu), 255);
    const uint32_t col_key   = bgra((uint8_t)((acc >> 16) & 0xFFu), (uint8_t)((acc >> 8) & 0xFFu), (uint8_t)(acc & 0xFFu), 255);
    const uint32_t col_act   = col_title;
    const uint32_t col_muted = bgra((uint8_t)((mut >> 16) & 0xFFu), (uint8_t)((mut >> 8) & 0xFFu), (uint8_t)(mut & 0xFFu), 255);

    fill_rect(pixels, w, h, 0, 0, w, h, col_bg);

    /* Header */
    int title_scale = 2;
    draw_text(pixels, w, h, pad_x, pad_y, title_scale, col_title, "WLS-WM KEYBINDINGS");
    fill_rect(pixels, w, h, pad_x, pad_y + 26, w - pad_x * 2, 2, col_div);

    /* Keybinding rows (1 or 2 columns) */
    int pill_h = (scale == 2) ? 20 : 13;
    int pill_pad_y = (scale == 2) ? 2 : 2;
    int key_pad_x = (scale == 2) ? 12 : 8;
    int act_gap = (scale == 2) ? 12 : 10;
    for (int i = 0; i < total; i++) {
        int c = (cols == 2 && i >= rows) ? 1 : 0;
        int r = (c == 0) ? i : (i - rows);
        int bx = pad_x + c * (pane_w + col_gap);
        int y = pad_y + header_h + r * row_h;
        int kw = (int)strlen(keys[i]) * char_w + key_pad_x;
        fill_rect(pixels, w, h, bx - 3, y - pill_pad_y, kw, pill_h, col_pill);
        draw_text(pixels, w, h, bx + 2, y, scale, col_key, keys[i]);
        draw_text(pixels, w, h, bx + key_col_w + act_gap, y, scale, col_act, acts[i]);
    }

    /* Footer hint */
    int fy = h - pad_y - 12;
    fill_rect(pixels, w, h, pad_x, fy - 10, w - pad_x * 2, 1, col_div);
    draw_text(pixels, w, h, pad_x, fy, 1, col_muted,
              "Any key/click closes | Mod+L-Drag Move | Mod+R-Drag Resize | Mod+Scroll Pan");

    swm_vk_upload_overlay(s->vk, pixels, (uint32_t)w, (uint32_t)h);
    free(pixels);
    s->overlay_dirty = false;
}
