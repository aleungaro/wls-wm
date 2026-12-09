# scrollwm

A minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11** with a **Vulkan** renderer, combining ideas from [niri](https://github.com/YaLTeR/niri) and **Enlightenment**—built for high performance and **large displays (4K, 21:9, 32:9)**.

## Highlights (v0.5)

- **Zero compositor framework dependencies** — plain C11 + `Makefile` linking directly against `libwayland-server`, `libwayland-client`, `libvulkan`, `libxkbcommon`, `libdrm`, `libgbm`, `libseat`, and `libinput` (zero `libudev`/`systemd`/`wlroots`/`Cairo`/`FreeType`).
- **Dual Backend (Bare-Metal TTY DRM/KMS + Nested Wayland)** — auto-detects raw Linux TTY (`--drm`) vs nested Wayland (`--nested`), with rootless `libseat` session handoff, `Ctrl+Alt+F1..F12` VT switching, `libinput` + kernel `inotify` hotplug, 64×64 hardware cursor (plus Vulkan fallback cursor), and `mod = auto` (`Super` on TTY, `Alt` nested).
- **Unix Domain Socket NDJSON IPC & `scrollwm-msg` CLI** — `0600` same-UID (`SO_PEERCRED`) socket at `$XDG_RUNTIME_DIR/scrollwm-$WAYLAND_DISPLAY.sock` (exported via `$SCROLLWM_SOCKET`), event-driven `subscribe` stream (deduplicated JSON state snapshots for external bars/shelves), `get-state`, and safe WM `action` dispatch (`focus-workspace <N>`, `focus-column <N>`, `maximize-column`, etc.; raw shell `spawn` intentionally disallowed over IPC).
- **Vulkan-First Rendering & 4K Efficiency** — headless Vulkan-to-GBM scanout target on DRM/KMS, zero-copy fullscreen **Direct Scanout**, dynamic **VRR / Adaptive Sync** (`vrr = auto | on | off`), async per-frame SHM staging ring (zero `vkQueueWaitIdle` stalls), `VK_EXT_queue_family_foreign` DMA-BUF barriers, deferred 2-frame texture retirement, and zero-FBO Scale Overview zoom.
- **2D Spatial Canvas & Full Window Sizing** — dynamic vertical workspaces stacked along `Y`, each owning an infinite horizontal strip along `X`, with big-screen `%`/`px` width presets, maximize (`Mod+f`), true fullscreen (`Mod+Shift+f`), incremental resize (`Mod+=`/`Mod+-`), interactive `Mod+Right-Drag` resize, vertical column stacking (`consume-window` / `expel-window`), and `center-column`.
- **Enlightenment Remember Rules & Sticky PiP** — declarative per-app window rules (`rule = app_id:...`), floating windows (`Mod+v`, draggable with `Mod+Left-Drag`), and workspace-pinned sticky PiP windows (`Mod+s`).
- **External Shelves (`wlr-layer-shell`)** — run lightweight bars, docks, wallpapers, and launchers (`waybar`, `fuzzel`, `eww`, `mako`) with full anchor/margin/exclusive-strut support and keyboard interactivity.
- **Fractional HiDPI & Startup Output Config** — `wp_fractional_scale_manager_v1`, `wp_viewporter`, plus `resolution = WxH[@Hz]` and `scale = 1.25` directly in `config.conf`.
- **Built-in Hotkey Overlay & Hot Edges** — embedded bitmap bindings card (`Mod+F1` / `Mod+Shift+?`) and configurable edge dwell triggers (`edge = top-left, toggle-overview`).

## Dependencies

Build tools: `gcc`, `make`, `pkg-config`, `wayland-scanner`, `glslc`, `xxd`.

Libraries: `wayland`, `vulkan-icd-loader`, `vulkan-headers`, `libxkbcommon`, `libdrm`, `mesa` (`libgbm`), `seatd` (`libseat`), `libinput`.

On Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland vulkan-icd-loader vulkan-headers shaderc libxkbcommon libdrm mesa seatd libinput vim
```

## Build & Test

```bash
make test          # Build and run all layout, spring, workspace, rules, and config tests
make               # Build ./build/scrollwm
make clean         # Remove build artifacts
```

## Usage

```bash
./build/scrollwm                    # Auto-selects DRM/KMS on TTY or nested under Wayland
./build/scrollwm --drm              # Force bare-metal DRM/KMS + libseat + libinput mode
./build/scrollwm --nested           # Force nested Wayland mode
./build/scrollwm 1920 1080          # Override startup resolution via CLI
./build/scrollwm -c /path/to.conf   # Explicit config file

# IPC CLI (auto-discovers $SCROLLWM_SOCKET)
./build/scrollwm-msg get-state
./build/scrollwm-msg subscribe
./build/scrollwm-msg action focus-workspace 1
./build/scrollwm-msg action focus-column 0
./build/scrollwm-msg action maximize-column
```

Enable Vulkan validation layers:
```bash
SWM_VK_VALIDATION=1 ./build/scrollwm
```

## Configuration

`scrollwm` follows the **XDG Base Directory Specification**:
1. `--config <path>` or `-c <path>` CLI argument
2. `$SCROLLWM_CONFIG` environment variable
3. `$XDG_CONFIG_HOME/scrollwm/config.conf` (defaults to `~/.config/scrollwm/config.conf`) — **automatically created on first launch** if missing
4. Built-in defaults

### Example `config.conf`

```ini
backend        = auto                     # auto | nested | drm
output         = auto                     # auto | DP-1 | HDMI-A-1 | eDP-1
resolution     = 2560x1440@144            # WxH or WxH@Hz (CLI overrides)
scale          = 1.0                      # fractional HiDPI supported (0.5..4.0)
vrr            = auto                     # auto (fullscreen) | on | off
direct_scanout = true                     # zero-copy fullscreen DRM scanout bypass
mod            = auto                     # auto (Alt nested / Super TTY) | alt | super
center_mode    = on-overflow              # on-overflow | always | never
widths         = 33%, 50%, 66%, 100%      # supports % and px (e.g. 960px)
edge_dwell_ms  = 220                      # hot-edge trigger delay (ms)
natural_scroll = false                    # libinput natural scrolling
tap_to_click   = true                     # libinput touchpad tap-to-click
accel_speed    = 0.0                      # libinput pointer accel (-1.0..1.0)

# Enlightenment Remember window rules (match app_id: and/or title:)
rule = app_id:mpv, floating=true, sticky=true, width=640px, height=360px
rule = title:Picture-in-Picture, floating=true, sticky=true, width=560px, height=315px

# Enlightenment hot edges
edge = top-left, toggle-overview

bind = Mod+Return,         spawn alacritty
bind = Mod+Tab,            toggle-overview
bind = Mod+h,              focus-left
bind = Mod+l,              focus-right
bind = Mod+k,              focus-up
bind = Mod+j,              focus-down
bind = Mod+Shift+h,        move-left
bind = Mod+Shift+l,        move-right
bind = Mod+Shift+k,        move-workspace-up
bind = Mod+Shift+j,        move-workspace-down
bind = Mod+bracketleft,    consume-window
bind = Mod+bracketright,   expel-window
bind = Mod+r,              cycle-width
bind = Mod+f,              maximize-column
bind = Mod+Shift+f,        toggle-fullscreen
bind = Mod+equal,          resize-grow
bind = Mod+minus,          resize-shrink
bind = Mod+c,              center-column
bind = Mod+v,              toggle-floating
bind = Mod+s,              toggle-sticky
bind = Mod+q,              close
bind = Mod+F1,             show-hotkeys
bind = Mod+Shift+question, show-hotkeys
bind = Mod+Shift+r,        reload-config
bind = Mod+Shift+e,        quit
```

## Roadmap

- **v0.1:** Minimal nested Wayland + Vulkan compositor, scrollable strip, spring camera, XDG config, hotkey overlay.
- **v0.2:** 2D dynamic workspaces, column stacking (`consume`/`expel`), big-screen `%`/`px` presets, `center-column`, zero-FBO Scale Windows Overview, Enlightenment hot edges.
- **v0.3 / v0.3.1:** Startup `resolution`/`scale` config, Enlightenment Remember rules, floating & sticky PiP windows (`Mod+Left-Drag`), maximize/fullscreen/resize (`Mod+Right-Drag`), `wlr-layer-shell` shelves, fractional scaling & viewporter, async SHM staging ring, security/perf hardening.
- **v0.4:** Bare-metal DRM/KMS + GBM + `libseat` + `libinput` (zero `libudev`, kernel `inotify` hotplug), headless Vulkan scanout, zero-copy fullscreen Direct Scanout, dynamic VRR / Adaptive Sync, 64×64 hardware cursor (+ Vulkan fallback), `Ctrl+Alt+F1..F12` VT switching, `VK_EXT_queue_family_foreign` barriers, `mod = auto`.
- **v0.5 (Current):** Secure `0600` Unix domain socket NDJSON IPC (`get-state`, coalesced `subscribe` stream, safe `action` dispatch with `focus-workspace`/`focus-column`) and zero-dep `scrollwm-msg` CLI for sister top bars & scripting.
