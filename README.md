# wls-wm — Wayland Simple Window Manager

**Wayland Simple Window Manager**: a minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11 + Vulkan** (`v0.20.1`) — inspired by [niri](https://github.com/YaLTeR/niri) and **Enlightenment**, built for high performance and large displays (4K, Retina, 21:9, 32:9).

Part of the **Wayland Simple (`wls`)** suite, pairing natively with [wls-topbar](https://github.com/aleungaro/wls-topbar) (Wayland Simple Topbar) and [wls-term](https://github.com/aleungaro/wls-term) (Wayland Simple Terminal).

## Key Features

- **Zero compositor frameworks** — plain C11 + `Makefile` linking directly against 8 libraries (`wayland-server`, `wayland-client`, `xkbcommon`, `vulkan`, `libdrm`, `libgbm`, `libseat`, `libinput`; no `wlroots`, `Smithay`, `GTK`, `Cairo`, `FreeType`, or `libudev`).
- **Dual Backend (Bare-Metal TTY + Nested Wayland)** — runs directly on a Linux TTY via atomic DRM/KMS (`IN_FENCE_FD` explicit sync with automatic legacy `drmModePageFlip` fallback) + GBM + `libseat` + `libinput` (with `Ctrl+Alt+F1..F12` VT switching, 64×64 hardware cursor, zero-copy fullscreen **Direct Scanout**, dynamic **VRR**, live **DRM output switching** & `NETLINK_KOBJECT_UEVENT` hotplug failover, and DPMS `output-off`/`output-on`), or nested inside another Wayland compositor (`niri`, `sway`, `hyprland`).
- **2D Spatial Canvas** — dynamic vertical workspaces (`Y`) with infinite horizontal strips (`X`), critically damped spring camera, big-screen `%`/`px` width presets, vertical column stacking, maximize (`Mod+f`), true fullscreen (`Mod+Shift+f`), incremental resize (`Mod+=`/`Mod+-`), direct workspace/column jumps, and interactive `Mod+Right-Drag` resize.
- **Enlightenment Ergonomics** — declarative Remember window rules (`rule = app_id:...`), floating & workspace-pinned sticky PiP windows (`Mod+Left-Drag`), zero-FBO Scale Windows Overview (`Mod+Tab`), hot corners (`edge = top-left, toggle-overview`), 3/4-finger touchpad swipe gestures on TTY, and a built-in bitmap hotkey overlay (`Mod+F1`).
- **Live HiDPI & External Display Support** — live `output-scale <f>` (`0.5..4.0`) with instant fractional-scale, `wl_output`, layout, and cursor updates; live `switch-output [name]` across connected DRM displays (`eDP-1`, `DP-1`, `HDMI-A-1`, `USB-1`) with per-output scale memory and zero Vulkan texture drops, plus automatic hotplug disconnect failover.
- **25 Wayland Protocols** — `wl_compositor`, `wl_subcompositor`, `wl_output`, `wl_seat` (v8 kinetic scroll), `wl_data_device_manager` (v3 clipboard + drag-and-drop), `xdg_wm_base` (toplevels, popups, positioners), `xdg-decoration-v1`, `wlr-layer-shell-v1`, `wp_fractional_scale_v1`, `wp_viewporter`, `linux-dmabuf-v1` (v4 feedback + multi-plane compressed RGB CCS/DCC), `linux-drm-syncobj-v1` (explicit sync), `wlr-output-management-v1` (v4 multi-output configuration), `xdg-output-v1`, `ext-idle-notify-v1`, `idle-inhibit-v1`, `ext-session-lock-v1` (`swaylock`), `wp_cursor_shape_v1`, `xdg-activation-v1`, `primary-selection-v1`, `wlr-screencopy-v1` (v3 damage-paced + cursor overlay for `grim`/`slurp`/`wf-recorder`), `wlr-data-control-v1` (v2 for `wl-copy`/`wl-paste`/`cliphist`), `pointer-gestures-v1` (v3 pinch/hold/swipe), `text-input-v3`, and `input-method-v2` (`fcitx5`/`ibus`).
- **NDJSON Unix Socket IPC** — `0600` peer-UID-verified Unix domain socket (`$WLS_WM_SOCKET`) with `get-state`, `get-windows`, `subscribe`, and `action` via the `wls-wm-msg` CLI.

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

Installed files include `/usr/bin/wls-wm`, `/usr/bin/wls-wm-msg`, `/usr/share/wayland-sessions/wls-wm.desktop`, `/usr/share/wls-wm/config*.conf`, and man pages (`man wls-wm`, `man wls-wm-msg`).

## How to Run

### 1. Bare-Metal TTY (DRM/KMS)
Switch to a free TTY (`Ctrl+Alt+F3`), log in, and launch with the TTY config (`mod = super+ctrl`, native Retina scaling, auto-starts `wls-topbar` and `swayidle`):
```bash
./build/wls-wm -c ./config.tty.conf
```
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
./build/wls-wm --help             # Show CLI usage
./build/wls-wm --version          # Print version (wls-wm 0.20.0)
./build/wls-wm 1920 1080          # Override startup resolution
```

### 4. Diagnostics & IPC (`wls-wm-msg`)
```bash
# Log attached libinput devices and every key/modifier event on TTY:
WLS_WM_DEBUG_INPUT=1 ./build/wls-wm -c ./config.tty.conf 2>/tmp/wls-wm-tty.log

# Enable Vulkan validation layers:
WLS_WM_VK_VALIDATION=1 ./build/wls-wm -c ./config.nested.conf

# Optional DRM scanout / submit overrides (bare-metal troubleshooting):
WLS_WM_LINEAR_SCANOUT=1 ./build/wls-wm -c ./config.tty.conf   # Force linear GBM scanout BOs
WLS_WM_SYNC_SUBMIT=0 ./build/wls-wm -c ./config.tty.conf      # Opt out of default synchronous DRM Vulkan submit wait

# Query or control a running session via IPC:
./build/wls-wm-msg get-state
./build/wls-wm-msg get-windows
./build/wls-wm-msg subscribe
./build/wls-wm-msg action focus-workspace 1
./build/wls-wm-msg action move-to-workspace 2
./build/wls-wm-msg action focus-column 0
./build/wls-wm-msg action focus-window 1
./build/wls-wm-msg action focus-previous
./build/wls-wm-msg action toggle-scratchpad
./build/wls-wm-msg action switch-kb-layout
./build/wls-wm-msg action maximize-column
./build/wls-wm-msg action output-scale 1.5
./build/wls-wm-msg action switch-output          # Cycle connected DRM displays
./build/wls-wm-msg action switch-output DP-1     # Switch to a specific DRM connector
```

### 5. Running Native Wayland Browsers
- **Firefox**: runs natively on Wayland out of the box (`MOZ_ENABLE_WAYLAND=1 firefox`).
- **Chrome / Chromium / Electron**: since `wls-wm` is pure Wayland (no XWayland), launch with `--ozone-platform=wayland` or add `--ozone-platform-hint=auto` to `~/.config/chrome-flags.conf`.

## Configuration

Lookup order:
1. `-c <path>` / `--config <path>`
2. `$WLS_WM_CONFIG`
3. `$XDG_CONFIG_HOME/wls-wm/config.conf` (defaults to `~/.config/wls-wm/config.conf`, auto-created on first run)

Two ready-to-use configs are included in the repo:
- [`config.tty.conf`](config.tty.conf) — bare-metal DRM/KMS (`mod = super+ctrl`, `3072x1920@60`, `scale = 2.0`, auto-starts `wls-topbar` & `swayidle`)
- [`config.nested.conf`](config.nested.conf) — nested inside `niri`/Wayland (`mod = alt`, `1280x720`, `scale = 1.0`, auto-starts `wls-topbar`)

### Default Keybindings

| Shortcut | Action |
|---|---|
| `Mod+Return` | Spawn terminal (`wls-term`) |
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
| `Mod+Shift+e` | Quit `wls-wm` |
| 3-finger swipe L/R / U/D (TTY) | Focus left/right column / switch workspace up/down |
| 4-finger swipe U/D (TTY) | Open / close Scale Windows Overview |

Additional bindable/IPC actions: `focus-workspace <N>`, `move-to-workspace <N>`, `focus-column <N>`, `focus-window <id>` (IPC), `focus-previous`, `toggle-scratchpad`, `switch-kb-layout`, `output-scale <f>`, `switch-output [name]`, `output-off`, `output-on`. Optional config keys include `focus_follows_mouse = true|false`, `background_color = #RRGGBB`, and `focus_ring_color = #RRGGBB`.

## Documentation & License

- Man pages: `man wls-wm` ([`extra/wls-wm.1`](extra/wls-wm.1)), `man wls-wm-msg` ([`extra/wls-wm-msg.1`](extra/wls-wm-msg.1))
- Benchmarks: [BENCHMARKS.md](BENCHMARKS.md)
- Release history: [CHANGELOG.md](CHANGELOG.md)
- License: [MIT](LICENSE)
