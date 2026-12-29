# wls-wm — Wayland Simple Window Manager

**Wayland Simple Window Manager**: a minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11 + Vulkan** (`v0.22.0`) — inspired by [niri](https://github.com/YaLTeR/niri) and **Enlightenment**, built for high performance and large displays (4K, Retina, 21:9, 32:9).

Part of the **Wayland Simple (`wls`)** suite, pairing natively with [wls-topbar](https://github.com/aleungaro/wls-topbar) (Wayland Simple Topbar) and [wls-term](https://github.com/aleungaro/wls-term) (Wayland Simple Terminal).

## Key Features

- **Zero compositor frameworks** — plain C11 + `Makefile` linking directly against 8 libraries (`wayland-server`, `wayland-client`, `xkbcommon`, `vulkan`, `libdrm`, `libgbm`, `libseat`, `libinput`; no `wlroots`, `Smithay`, `GTK`, `Cairo`, `FreeType`, or `libudev`).
- **Dual Backend (Bare-Metal TTY + Nested Wayland)** — runs directly on a Linux TTY via atomic DRM/KMS (`IN_FENCE_FD` explicit sync with automatic legacy `drmModePageFlip` fallback) + GBM + `libseat` + `libinput` (with `Ctrl+Alt+F1..F12` VT switching, 64×64 hardware cursor, zero-copy fullscreen **Direct Scanout**, dynamic **VRR**, live **DRM output switching** & `NETLINK_KOBJECT_UEVENT` hotplug failover, and DPMS `output-off`/`output-on`), or nested inside another Wayland compositor (`niri`, `sway`, `hyprland`).
- **2D Spatial Canvas** — dynamic vertical workspaces (`Y`) with infinite horizontal strips (`X`), critically damped spring camera, big-screen `%`/`px` width presets, vertical column stacking, maximize (`Mod+f`), true fullscreen (`Mod+Shift+f`), incremental resize (`Mod+=`/`Mod+-`), direct workspace/column jumps, and interactive `Mod+Right-Drag` resize.
- **Enlightenment Ergonomics** — declarative Remember window rules (`rule = app_id:...`), floating & workspace-pinned sticky PiP windows (`Mod+Left-Drag`), zero-FBO Scale Windows Overview (`Mod+Tab`), hot corners (`edge = top-left, toggle-overview`), 3/4-finger touchpad swipe gestures on TTY, and a built-in bitmap hotkey overlay (`Mod+F1`).
- **Live HiDPI & Multi-Monitor Support** — live `output-scale <f>` (`0.5..4.0`) with instant fractional-scale, `wl_output`, layout, and cursor updates; `resolution = auto` (preferred DRM mode) and per-connector `output_rule = <NAME>, mode=..., scale=...`; automatic multi-CRTC startup across connected displays (`eDP-1`, `DP-1`, `HDMI-A-1`, `USB-1`) with per-head `wl_output` globals, per-output `wls-topbar` layers, per-output scale memory, per-output workspaces, `wlr-output-management-v1` mode switching, and automatic hotplug disconnect failover.
- **25 Wayland Protocols** — `wl_compositor`, `wl_subcompositor`, `wl_output`, `wl_seat` (v8 kinetic scroll), `wl_data_device_manager` (v3 clipboard + drag-and-drop), `xdg_wm_base` (toplevels, popups, positioners), `xdg-decoration-v1`, `wlr-layer-shell-v1`, `wp_fractional_scale_v1`, `wp_viewporter`, `linux-dmabuf-v1` (v4 feedback + multi-plane compressed RGB CCS/DCC), `linux-drm-syncobj-v1` (explicit sync), `wlr-output-management-v1` (v4 multi-output configuration), `xdg-output-v1`, `ext-idle-notify-v1`, `idle-inhibit-v1`, `ext-session-lock-v1` (`swaylock`), `wp_cursor_shape_v1`, `xdg-activation-v1`, `primary-selection-v1`, `wlr-screencopy-v1` (v3 damage-paced + cursor overlay for `grim`/`slurp`/`wf-recorder`), `wlr-data-control-v1` (v2 for `wl-copy`/`wl-paste`/`cliphist`), `pointer-gestures-v1` (v3 pinch/hold/swipe), `text-input-v3`, and `input-method-v2` (`fcitx5`/`ibus`).
- **NDJSON Unix Socket IPC** — `0600` peer-UID-verified Unix domain socket (`$WLS_WM_SOCKET`) with `get-state`, `get-windows`, `get-diagnostics`, `subscribe`, and `action` via the `wls-wm-msg` CLI.

## Dependencies

**Build tools:** `gcc`, `make`, `pkgconf`, `wayland-scanner`, `glslc` (`shaderc`), `xxd` (`vim`)  
**Direct runtime libraries (8):** `wayland-server`, `wayland-client`, `xkbcommon`, `vulkan`, `libdrm`, `gbm` (`mesa`), `libseat` (`seatd`), `libinput`

Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland vulkan-icd-loader vulkan-headers shaderc libxkbcommon libdrm mesa seatd libinput vim
```

## Build, Test & Install

```bash
make clean all test soak bench  # Clean build, unit tests, ASan+UBSan soak suite, and benchmarks
make                            # Build ./build/wls-wm and ./build/wls-wm-msg
make test                       # Build and run ./build/test_core
make soak                       # Build and run ./build/test_soak under AddressSanitizer + UBSan + LSan
make bench                      # Build and run ./build/bench (see BENCHMARKS.md)
```

### Install / Uninstall

```bash
sudo make PREFIX=/usr/local install     # Install binaries, man pages, session entry, configs & LICENSE
sudo make PREFIX=/usr/local uninstall   # Remove installed files
```

Supports `DESTDIR` for staged packaging (e.g. `make PREFIX=/usr DESTDIR=/tmp/stage install`).

### Arch Linux

An Arch Linux `PKGBUILD` and `.SRCINFO` are provided in [`extra/`](extra/):

```bash
cd extra
makepkg -si
```

Installed files include `/usr/bin/wls-wm`, `/usr/bin/wls-wm-msg`, `/usr/bin/wls-theme`, `/usr/bin/wls-window-switcher`, `/usr/bin/wls-doctor`, `/usr/share/wayland-sessions/wls-wm.desktop`, `/usr/share/wls-wm/config*.conf`, and man pages (`man wls-wm`, `man wls-wm-msg`).

### Arch Linux / CachyOS, GPU Drivers & Display Managers

- **Vulkan ICDs:** install the driver matching your GPU:
  - **Intel:** `vulkan-intel`
  - **AMD:** `vulkan-radeon`
  - **NVIDIA:** `nvidia-utils` + kernel parameter `nvidia_drm.modeset=1` (verify with `wls-doctor`)
- **Seat management:** works with `systemd-logind` out of the box (including **SDDM** and **GDM** via `/usr/share/wayland-sessions/wls-wm.desktop`), or standalone `seatd` (`sudo systemctl enable --now seatd && sudo usermod -aG seat "$USER"`).
- **Pre-flight diagnostics:** run `wls-doctor` before launching from a TTY to verify Vulkan ICDs, DRM devices, seatd/logind, config syntax, shared theme, and optional helpers.

## How to Run

### 1. Bare-Metal TTY (DRM/KMS)
Switch to a free TTY (`Ctrl+Alt+F3`), log in, and launch with the generic TTY config (`mod = super`, auto-starts `wls-topbar` if installed and `swayidle`):
```bash
./build/wls-wm -c ./config.tty.conf
```
For MacBook Retina + `keyd` (`mod = super+ctrl`, `3072x1920@60`, `scale = 2.0`, `us` `intl`), use `./config.macbook.conf`.
Use `Ctrl+Alt+F1..F12` to switch VTs, and `Mod+Shift+e` to exit cleanly back to the TTY.

### 2. Nested inside `niri` (or another Wayland WM)
Uses `mod = alt` (Left Option) so shortcuts never conflict with the host compositor:
```bash
./build/wls-wm -c ./config.nested.conf
```

### 3. Default / CLI Overrides
```bash
./build/wls-wm                    # Auto-detects DRM on TTY or nested under Wayland
./build/wls-wm --drm              # Force bare-metal DRM/KMS
./build/wls-wm --nested           # Force nested Wayland
./build/wls-wm --check-config     # Validate config & XKB keymap, then exit 0/1
./build/wls-wm --log /tmp/wm.log  # Append structured logs to a file
./build/wls-wm --help             # Show CLI usage
./build/wls-wm --version          # Print version (wls-wm 0.22.0); -v / -V aliases
./build/wls-wm 1920 1080          # Override startup resolution
```

### 4. Diagnostics & IPC (`wls-wm-msg`)
```bash
# Structured log verbosity (error | warn | info | debug):
WLS_WM_LOG=debug ./build/wls-wm --log /tmp/wls-wm.log

# Atomically hot-reload configuration via SIGHUP:
pkill -HUP wls-wm

# Log attached libinput devices and every key/modifier event on TTY:
WLS_WM_DEBUG_INPUT=1 ./build/wls-wm -c ./config.tty.conf 2>/tmp/wls-wm-tty.log

# Enable Vulkan validation layers:
WLS_WM_VK_VALIDATION=1 ./build/wls-wm -c ./config.nested.conf

# Optional DRM / Vulkan overrides (bare-metal troubleshooting):
WLS_WM_LINEAR_SCANOUT=1 ./build/wls-wm -c ./config.tty.conf         # Force linear GBM scanout BOs
WLS_WM_SYNC_SUBMIT=0 ./build/wls-wm -c ./config.tty.conf            # Opt out of default synchronous DRM Vulkan submit wait
WLS_WM_VK_PREFER_DGPU=1 ./build/wls-wm -c ./config.tty.conf         # Prefer discrete GPU during Vulkan device selection
WLS_WM_NO_AUTO_MULTI_OUTPUT=1 ./build/wls-wm -c ./config.tty.conf   # Disable automatic secondary DRM output activation

# Environment & GPU pre-flight diagnostic check:
wls-doctor

# Query or control a running session via IPC:
./build/wls-wm-msg get-state
./build/wls-wm-msg get-windows
./build/wls-wm-msg get-diagnostics
./build/wls-wm-msg subscribe
./build/wls-wm-msg action focus-workspace 1
./build/wls-wm-msg action move-to-workspace 2
./build/wls-wm-msg action focus-column 0
./build/wls-wm-msg action focus-window 1
./build/wls-wm-msg action focus-previous
./build/wls-wm-msg action toggle-scratchpad
./build/wls-wm-msg action scratchpad-add
./build/wls-wm-msg action scratchpad-next
./build/wls-wm-msg action unscratchpad
./build/wls-wm-msg action switch-kb-layout
./build/wls-wm-msg action maximize-column
./build/wls-wm-msg action output-scale 1.5
./build/wls-wm-msg action switch-output          # Cycle connected DRM displays
./build/wls-wm-msg action switch-output DP-1     # Switch to a specific DRM connector
./build/wls-wm-msg action focus-output next      # Focus next active multi-CRTC output
./build/wls-wm-msg action move-to-output DP-1    # Move focused window to output DP-1

# Interactive window switcher (get-windows -> fuzzel/wmenu/rofi -> focus-window):
wls-window-switcher
# Or bind directly in config.conf:
#   bind = Mod+w, spawn wls-window-switcher

# Switch shared suite theme (~/.config/wls/theme.conf) and live-reload wls-wm, wls-topbar & wls-term:
wls-theme dark
wls-theme light
```

### 5. Wayland Environment Variables & App Compatibility
`wls-wm` is pure Wayland (zero XWayland). Recommended session environment variables (e.g. in `~/.config/environment.d/wls.conf` or shell profile):
```bash
MOZ_ENABLE_WAYLAND=1
QT_QPA_PLATFORM=wayland
ELECTRON_OZONE_PLATFORM_HINT=auto
SDL_VIDEODRIVER=wayland
```
- **Firefox:** native Wayland (`MOZ_ENABLE_WAYLAND=1`).
- **Chrome / Chromium / Electron:** native Wayland via `ELECTRON_OZONE_PLATFORM_HINT=auto` or `--ozone-platform=wayland` in `~/.config/chrome-flags.conf`.
- **Legacy X11 apps (optional):** run rootless [`xwayland-satellite`](https://github.com/Supreeeme/xwayland-satellite) when needed without adding XWayland complexity to the compositor.

## Configuration

Lookup order:
1. `-c <path>` / `--config <path>`
2. `$WLS_WM_CONFIG`
3. `$XDG_CONFIG_HOME/wls-wm/config.conf` (defaults to `~/.config/wls-wm/config.conf`, auto-created on first run)

Three ready-to-use configs are included in the repo:
- [`config.tty.conf`](config.tty.conf) — generic bare-metal DRM/KMS (`mod = super`, `1920x1080@60`, `scale = 1.0`, auto-starts `wls-topbar` if installed & `swayidle`)
- [`config.macbook.conf`](config.macbook.conf) — MacBook Retina bare-metal DRM/KMS (`mod = super+ctrl`, `3072x1920@60`, `scale = 2.0`, `xkb_variant = intl`, `natural_scroll = true`)
- [`config.nested.conf`](config.nested.conf) — nested inside `niri`/Wayland (`mod = alt`, `1280x720`, `scale = 1.0`)

### Default Keybindings

| Shortcut | Action |
|---|---|
| `Mod+Return` | Spawn terminal (`wls-term`) |
| `Mod+d` | Spawn app launcher (`fuzzel` / `wmenu-run` / `rofi`) |
| `Mod+b` | Spawn default web browser (`gtk-launch` / `xdg-open` fallback) |
| `Mod+Tab` | Toggle Scale Windows Overview (or top-left hot corner) |
| `Mod+grave` | Switch focus to previous window (`focus-previous`) |
| `Mod+w` | Open interactive window switcher (`wls-window-switcher`) |
| `Mod+u` / `Mod+Shift+u` / `Mod+Ctrl+u` | Toggle / add to / cycle floating scratchpad (`toggle-scratchpad`, `scratchpad-add`, `scratchpad-next`) |
| `Mod+p` | Cycle connected DRM outputs (`switch-output`) |
| `Mod+1..5` / `Mod+Shift+1..5` | Focus workspace 1..5 / move window to workspace 1..5 |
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
| `Mod+Shift+r` | Hot-reload config (or send `SIGHUP`) |
| `Mod+Shift+e` | Quit `wls-wm` |
| `Print` / `Shift+Print` | Capture full-screen / region screenshot (`grim` / `slurp`) |
| `XF86Audio*` / `XF86MonBrightness*` | Volume, sink & mic mute (`wpctl`), and backlight (`brightnessctl`) |
| 3-finger swipe L/R / U/D (TTY) | Focus left/right column / switch workspace up/down |
| 4-finger swipe U/D (TTY) | Open / close Scale Windows Overview |

Additional bindable/IPC actions: `focus-workspace <N>`, `move-to-workspace <N>`, `focus-column <N>`, `focus-window <id>` (IPC), `focus-previous`, `toggle-scratchpad`, `scratchpad-add`, `scratchpad-next`, `unscratchpad`, `switch-kb-layout`, `output-scale <f>`, `switch-output [name]`, `focus-output <next|prev|name>`, `move-to-output <next|prev|name>`, `output-off`, `output-on`. Optional config keys include `resolution = auto` (default), `output_rule = DP-1, mode=2560x1440@144, scale=1.25` (per-connector DRM rules), `theme = ~/.config/wls/theme.conf` (auto-loaded if present; explicit keys override theme tokens), `gap` (`0..64`, default `12`), `corner_radius` (`0..32`, default `10`), `focus_follows_mouse = true|false`, `background_color = #14171E`, and `focus_ring_color = #7FC8FF` (booleans accept `true|false|on|off|yes|no|1|0`).

## Documentation & License

- Man pages: `man wls-wm` ([`extra/wls-wm.1`](extra/wls-wm.1)), `man wls-wm-msg` ([`extra/wls-wm-msg.1`](extra/wls-wm-msg.1))
- Benchmarks: [BENCHMARKS.md](BENCHMARKS.md)
- Release history: [CHANGELOG.md](CHANGELOG.md)
- License: [MIT](LICENSE)
