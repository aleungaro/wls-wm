# scrollwm

A minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11 + Vulkan** (`v0.11.0`) — inspired by [niri](https://github.com/YaLTeR/niri) and **Enlightenment**, built for high performance and large displays (4K, Retina, 21:9, 32:9).

Pairs natively with [scrolltb](../scrolltb), a lean macOS-inspired top bar.

## Key Features

- **Zero compositor frameworks** — plain C11 + `Makefile` linking directly against 8 libraries (`wayland-server`, `wayland-client`, `xkbcommon`, `vulkan`, `libdrm`, `libgbm`, `libseat`, `libinput`; no `wlroots`, `Smithay`, `GTK`, `Cairo`, `FreeType`, or `libudev`).
- **Dual Backend (Bare-Metal TTY + Nested Wayland)** — runs directly on a Linux TTY via DRM/KMS + GBM + `libseat` + `libinput` (with `Ctrl+Alt+F1..F12` VT switching, 64×64 hardware cursor, zero-copy fullscreen **Direct Scanout**, dynamic **VRR**, live **DRM output switching** & `NETLINK_KOBJECT_UEVENT` hotplug failover, and DPMS `output-off`/`output-on`), or nested inside another Wayland compositor (`niri`, `sway`, `hyprland`).
- **2D Spatial Canvas** — dynamic vertical workspaces (`Y`) with infinite horizontal strips (`X`), critically damped spring camera, big-screen `%`/`px` width presets, vertical column stacking, maximize (`Mod+f`), true fullscreen (`Mod+Shift+f`), incremental resize (`Mod+=`/`Mod+-`), direct workspace/column jumps, and interactive `Mod+Right-Drag` resize.
- **Enlightenment Ergonomics** — declarative Remember window rules (`rule = app_id:...`), floating & workspace-pinned sticky PiP windows (`Mod+Left-Drag`), zero-FBO Scale Windows Overview (`Mod+Tab`), hot corners (`edge = top-left, toggle-overview`), 3/4-finger touchpad swipe gestures on TTY, and a built-in bitmap hotkey overlay (`Mod+F1`).
- **Live HiDPI & External Display Support** — live `output-scale <f>` (`0.5..4.0`) with instant fractional-scale, `wl_output`, layout, and cursor updates; live `switch-output [name]` across connected DRM displays (`eDP-1`, `DP-1`, `HDMI-A-1`, `USB-1`) without dropping Vulkan client textures, plus automatic hotplug disconnect failover.
- **18 Wayland Protocols** — `wl_compositor`, `wl_subcompositor`, `wl_output`, `wl_seat`, `wl_data_device_manager` (v3 clipboard + drag-and-drop), `xdg_wm_base` (toplevels, popups, positioners), `xdg-decoration-v1`, `wlr-layer-shell-v1`, `wp_fractional_scale_v1`, `wp_viewporter`, `linux-dmabuf-v1` (v4 feedback), `ext-idle-notify-v1`, `idle-inhibit-v1`, `ext-session-lock-v1` (`swaylock`), `wp_cursor_shape_v1`, `xdg-activation-v1`, `primary-selection-v1`, and `wlr-screencopy-v1` (`grim` / `slurp`).
- **NDJSON Unix Socket IPC** — `0600` peer-UID-verified Unix domain socket (`$SCROLLWM_SOCKET`) with `get-state`, `get-windows`, `subscribe`, and `action` via the `scrollwm-msg` CLI.

## Dependencies

**Build tools:** `gcc`, `make`, `pkgconf`, `wayland-scanner`, `glslc` (`shaderc`), `xxd` (`vim`)  
**Direct runtime libraries (8):** `wayland-server`, `wayland-client`, `xkbcommon`, `vulkan`, `libdrm`, `gbm` (`mesa`), `libseat` (`seatd`), `libinput`

Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland vulkan-icd-loader vulkan-headers shaderc libxkbcommon libdrm mesa seatd libinput vim
```

## Build & Test

```bash
make clean all test   # Clean build (scrollwm + scrollwm-msg) and run all unit & live IPC tests
make                  # Build ./build/scrollwm and ./build/scrollwm-msg
make test             # Build and run ./build/test_core
```

## How to Run

### 1. Bare-Metal TTY (DRM/KMS)
Switch to a free TTY (`Ctrl+Alt+F3`), log in, and launch with the TTY config (`mod = super+ctrl`, native Retina scaling, auto-starts `scrolltb` and `swayidle`):
```bash
./build/scrollwm -c ./config.tty.conf
```
Use `Ctrl+Alt+F1..F12` to switch VTs, and `Mod+Shift+e` to exit cleanly back to the TTY.

### 2. Nested inside `niri` (or another Wayland WM)
Uses `mod = alt` (Left Option) so shortcuts never conflict with the host compositor:
```bash
./build/scrollwm -c ./config.nested.conf
```

### 3. Default / CLI Overrides
```bash
./build/scrollwm                    # Auto-detects DRM on TTY or nested under Wayland
./build/scrollwm --drm              # Force bare-metal DRM/KMS
./build/scrollwm --nested           # Force nested Wayland
./build/scrollwm 1920 1080          # Override startup resolution
```

### 4. Diagnostics & IPC (`scrollwm-msg`)
```bash
# Log attached libinput devices and every key/modifier event on TTY:
SWM_DEBUG_INPUT=1 ./build/scrollwm -c ./config.tty.conf 2>/tmp/scrollwm-tty.log

# Enable Vulkan validation layers:
SWM_VK_VALIDATION=1 ./build/scrollwm -c ./config.nested.conf

# Query or control a running session via IPC:
./build/scrollwm-msg get-state
./build/scrollwm-msg get-windows
./build/scrollwm-msg subscribe
./build/scrollwm-msg action focus-workspace 1
./build/scrollwm-msg action move-to-workspace 2
./build/scrollwm-msg action focus-column 0
./build/scrollwm-msg action maximize-column
./build/scrollwm-msg action output-scale 1.5
./build/scrollwm-msg action switch-output          # Cycle connected DRM displays
./build/scrollwm-msg action switch-output DP-1     # Switch to a specific DRM connector
```

### 5. Running Native Wayland Browsers
- **Firefox**: runs natively on Wayland out of the box (`MOZ_ENABLE_WAYLAND=1 firefox`).
- **Chrome / Chromium / Electron**: since `scrollwm` is pure Wayland (no XWayland), launch with `--ozone-platform=wayland` or add `--ozone-platform-hint=auto` to `~/.config/chrome-flags.conf`.

## Configuration

Lookup order:
1. `-c <path>` / `--config <path>`
2. `$SCROLLWM_CONFIG`
3. `$XDG_CONFIG_HOME/scrollwm/config.conf` (defaults to `~/.config/scrollwm/config.conf`, auto-created on first run)

Two ready-to-use configs are included in the repo:
- [`config.tty.conf`](config.tty.conf) — bare-metal DRM/KMS (`mod = super+ctrl`, `3072x1920@60`, `scale = 2.0`, auto-starts `scrolltb` & `swayidle`)
- [`config.nested.conf`](config.nested.conf) — nested inside `niri`/Wayland (`mod = alt`, `1280x720`, `scale = 1.0`, auto-starts `scrolltb`)

### Default Keybindings

| Shortcut | Action |
|---|---|
| `Mod+Return` | Spawn terminal (`niri-term`) |
| `Mod+b` | Spawn default web browser (`xdg-settings`) |
| `Mod+Tab` | Toggle Scale Windows Overview (or top-left hot corner) |
| `Mod+h / l` (or Arrows) | Focus left / right column |
| `Mod+k / j` (or Arrows) | Focus up / down (stack or workspace) |
| `Mod+Shift+h / l` | Move column left / right |
| `Mod+Shift+k / j` | Throw window to workspace up / down |
| `Mod+[ / ]` | Consume / expel window into vertical column stack |
| `Mod+r` | Cycle column width preset (`33%`, `50%`, `66%`, `100%`) |
| `Mod+f` / `Mod+Shift+f` | Maximize column / toggle true fullscreen |
| `Mod+=` / `Mod+-` | Grow / shrink window size |
| `Mod+c` | Center focused column |
| `Mod+v` / `Mod+s` | Toggle floating / toggle sticky PiP |
| `Mod+Left-Drag` / `Mod+Right-Drag` | Move floating window / resize any window |
| `Mod+q` / `Mod+Shift+q` | Close focused window / lock screen (`swaylock -f`) |
| `Mod+F1` / `Mod+Shift+?` | Toggle built-in hotkey overlay |
| `Mod+Shift+r` | Hot-reload config |
| `Mod+Shift+e` | Quit `scrollwm` |
| 3-finger swipe L/R / U/D (TTY) | Focus left/right column / switch workspace up/down |
| 4-finger swipe U/D (TTY) | Open / close Scale Windows Overview |

Additional bindable/IPC actions: `focus-workspace <N>`, `move-to-workspace <N>`, `focus-column <N>`, `output-scale <f>`, `switch-output [name]`, `output-off`, `output-on`.
