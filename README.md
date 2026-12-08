# scrollwm

A minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11** with a **Vulkan** renderer, inspired by [niri](https://github.com/YaLTeR/niri).

Instead of recursively shrinking windows into a fixed grid, `scrollwm` places windows into columns along an infinite horizontal strip and glides the viewport smoothly using critically damped spring physics.

## Highlights

- **Zero compositor framework dependencies** — plain C11 + `Makefile` linking directly against `libwayland-server`, `libwayland-client`, `libvulkan`, `libxkbcommon`, and `libdrm`.
- **Vulkan-first rendering** — single push-constant graphics pipeline with embedded SPIR-V shaders, analytical SDF rounded corners and focus rings, `wl_shm` uploads, and `zwp_linux_dmabuf_v1` zero-copy import (`VK_EXT_image_drm_format_modifier`).
- **Scrollable tiling & crisp scaling** — `f64` logical coordinates snapped to the physical pixel grid, spatial constancy (new windows never resize existing ones), CPU frustum culling, and an ephemeral scroll minimap indicator.
- **Analytical spring camera** — closed-form damped harmonic oscillator preserving momentum across retargets and dropping cleanly to zero wakeups when idle.
- **Built-in hotkey overlay** — zero-dependency bitmap overlay (`Mod+F1` / `Mod+Shift+?`) generated live from your active config and dismissed by any key or click.

## Dependencies

Build tools: `gcc`, `make`, `pkg-config`, `wayland-scanner`, `glslc`, `xxd`.

Libraries: `wayland`, `vulkan-icd-loader`, `vulkan-headers`, `libxkbcommon`, `libdrm`.

On Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland vulkan-icd-loader vulkan-headers shaderc libxkbcommon libdrm vim
```
*(Protocol XMLs for `xdg-shell`, `linux-dmabuf-v1`, and `xdg-decoration-unstable-v1` are vendored under `protocols/`.)*

## Build & Test

```bash
make test          # Build and run layout, spring, and config unit tests
make               # Build ./build/scrollwm
make clean         # Remove build artifacts
```

## Usage

Run `scrollwm` inside an existing Wayland session (nested Vulkan window):

```bash
./build/scrollwm                    # Default 1280x720 window
./build/scrollwm 1600 900           # Custom window dimensions
./build/scrollwm -c /path/to.conf   # Explicit config file
```

Enable Vulkan validation layers (requires `vulkan-validation-layers`):
```bash
SWM_VK_VALIDATION=1 ./build/scrollwm
```

On startup, `scrollwm` prints the Wayland socket it is serving (e.g., `WAYLAND_DISPLAY=wayland-2`). You can launch apps either with your configured `spawn` shortcuts or from another terminal:
```bash
WAYLAND_DISPLAY=wayland-2 alacritty
```

Press **`Alt+F1`** (or **`Alt+Shift+?`**) inside the window at any time to open the live keybindings overlay; press any key or click to close it.

## Configuration

`scrollwm` follows the **XDG Base Directory Specification** (like `niri`). Configuration is resolved in order:

1. `--config <path>` or `-c <path>` CLI argument
2. `$SCROLLWM_CONFIG` environment variable
3. `$XDG_CONFIG_HOME/scrollwm/config.conf` (defaults to `~/.config/scrollwm/config.conf`) — **automatically created on first run** if it does not exist
4. Built-in defaults

### Syntax

```ini
# Set what "Mod" resolves to:
#   alt   -> recommended when running nested inside niri/sway/hyprland
#   super -> recommended on bare-metal TTY
mod = alt

# Format: bind = <Modifiers>+<Key>, <action> [args]
bind = Mod+Return,         spawn alacritty
bind = Mod+h,              focus-left
bind = Mod+Left,           focus-left
bind = Mod+l,              focus-right
bind = Mod+Right,          focus-right
bind = Mod+Shift+h,        move-left
bind = Mod+Shift+Left,     move-left
bind = Mod+Shift+l,        move-right
bind = Mod+Shift+Right,    move-right
bind = Mod+r,              cycle-width
bind = Mod+q,              close
bind = Mod+F1,             show-hotkeys
bind = Mod+Shift+question, show-hotkeys
bind = Mod+Shift+r,        reload-config
bind = Mod+Shift+e,        quit
```

- **Modifiers:** `Mod`, `Alt` (`Mod1`), `Super` (`Logo`/`Mod4`), `Shift`, `Ctrl` (`Control`)
- **Keys:** Any XKB keysym name (case-insensitive), e.g., `Return`, `h`, `Left`, `F1`, `question`, `Tab`, `1`
- **Mouse/Touchpad:** `Mod + Scroll` (or horizontal scroll) smoothly pans the strip; clicking a window focuses and glides it into view.

### Available Actions

| Action | Description |
| :--- | :--- |
| `spawn <command...>` | Execute a shell command with `WAYLAND_DISPLAY` set to `scrollwm` |
| `focus-left` / `focus-right` | Focus the adjacent column and smoothly glide camera into view |
| `move-left` / `move-right` | Swap the focused column with its left or right neighbor |
| `cycle-width` | Cycle focused column width between `50%`, `67%`, and `100%` |
| `close` | Request graceful close (`xdg_toplevel.close`) on the focused window |
| `show-hotkeys` | Open the centered hotkey help overlay (closes on any key or click) |
| `reload-config` | Transactionally reload the config file (keeps active bindings on syntax error) |
| `quit` | Exit `scrollwm` cleanly |

### Live Reload

Edit `~/.config/scrollwm/config.conf` and press **`Mod+Shift+r`**. The parser validates the full file before applying changes; if a line has a syntax error, it prints `file:line: <reason>` to `stderr` and preserves your active session bindings.

## Project Structure

```text
scrollwm/
├── Makefile
├── config.conf              # Default config template
├── protocols/               # Vendored Wayland XML protocols
├── shaders/                 # GLSL shaders compiled to SPIR-V & embedded
├── src/
│   ├── main.c               # Event loop, frame pacing timer, CLI
│   ├── server.h             # Core types & backend/renderer boundaries
│   ├── config.c             # Zero-dependency config parser & XDG bootstrap
│   ├── layout.c             # Infinite horizontal strip & pixel snapping
│   ├── spring.c             # Closed-form damped spring physics
│   ├── overlay.c            # Embedded 8x8 bitmap font & hotkey overlay
│   ├── wl_core.c            # wl_compositor, wl_shm, wl_seat, wl_output
│   ├── xdg_shell.c          # xdg-shell + Server-Side Decorations
│   ├── dmabuf.c             # zwp_linux_dmabuf_v1 protocol
│   ├── vk_render.c          # Vulkan renderer, DMA-BUF import, SDF quads
│   └── backend_nested.c     # Nested Wayland host window & input backend
└── tests/
    └── test_core.c          # Unit tests (spring, layout, config/XDG)
```

## Roadmap

- **v0.1 (Current):** Nested Wayland + Vulkan compositor, scrollable strip, spring camera, DMA-BUF/SHM clients, XDG config with live reload, hotkey overlay.
- **Next:** Bare-metal DRM/KMS + GBM + `libseat` + `libinput` backend, explicit sync (`linux-drm-syncobj-v1`), vertical dynamic workspaces, and `wlr-layer-shell` support.
