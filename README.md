# scrollwm

A minimal, low-dependency, scrollable-tiling Wayland compositor written in **C11** with a **Vulkan** renderer, combining ideas from [niri](https://github.com/YaLTeR/niri) and **Enlightenment**—designed for high performance and **large displays (4K, 21:9, 32:9)**.

## Highlights (v0.2)

- **Zero compositor framework dependencies** — plain C11 + `Makefile` linking directly against `libwayland-server`, `libwayland-client`, `libvulkan`, `libxkbcommon`, and `libdrm`.
- **Vulkan-first rendering** — single push-constant graphics pipeline with embedded SPIR-V shaders, cached DMA-BUF textures (0 per-frame GPU waits), deferred 2-frame texture retirement, analytical SDF rounded corners & focus rings, and zero-FBO Scale Overview zoom.
- **2D Spatial Canvas (Enlightenment Virtual Grid × Niri Workspaces)** — dynamic vertical workspaces stacked along `Y` (with an always-ready trailing empty workspace), each owning an infinite horizontal strip along `X`.
- **Big-Screen Ergonomics** — configurable `%` and fixed `px` width presets (`33%, 50%, 66%, 100%` or `960px`), vertical column stacking (`consume-window` / `expel-window`), and on-demand `center-column` (`Mod+c`) / `center_mode = always` for neutral-neck ultrawide viewing.
- **Enlightenment Scale Windows Overview & Hot Edges** — smooth spring-animated zoom-out (`Mod+Tab` or top-left hot corner) with live cross-workspace clicking and keyboard navigation, plus configurable hot-edge dwell actions (`edge = ...`).
- **Built-in Hotkey Overlay** — zero-dependency embedded bitmap overlay (`Mod+F1` / `Mod+Shift+?`) generated live from your active config and dismissed by any key or click.

## Dependencies

Build tools: `gcc`, `make`, `pkg-config`, `wayland-scanner`, `glslc`, `xxd`.

Libraries: `wayland`, `vulkan-icd-loader`, `vulkan-headers`, `libxkbcommon`, `libdrm`.

On Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland vulkan-icd-loader vulkan-headers shaderc libxkbcommon libdrm vim
```

## Build & Test

```bash
make test          # Build and run layout, spring, workspace, overview, and config tests
make               # Build ./build/scrollwm
make clean         # Remove build artifacts
```

## Usage

Run `scrollwm` inside an existing Wayland session (nested Vulkan window):

```bash
./build/scrollwm                    # Default 1280x720 window
./build/scrollwm 1920 1080          # Custom window dimensions
./build/scrollwm -c /path/to.conf   # Explicit config file
```

Enable Vulkan validation layers (requires `vulkan-validation-layers`):
```bash
SWM_VK_VALIDATION=1 ./build/scrollwm
```

Press **`Alt+F1`** (or **`Alt+Shift+?`**) anytime to view active bindings, or push your cursor into the **top-left corner** / press **`Alt+Tab`** to open the **Scale Windows Overview**.

## Configuration

`scrollwm` follows the **XDG Base Directory Specification**:

1. `--config <path>` or `-c <path>` CLI argument
2. `$SCROLLWM_CONFIG` environment variable
3. `$XDG_CONFIG_HOME/scrollwm/config.conf` (defaults to `~/.config/scrollwm/config.conf`) — **automatically created on first launch** if missing
4. Built-in defaults

### Example `config.conf`

```ini
mod           = alt                       # alt (nested) | super (TTY)
center_mode   = on-overflow               # on-overflow | always | never
widths        = 33%, 50%, 66%, 100%       # supports % and px (e.g. 960px)
edge_dwell_ms = 220                       # hot-edge trigger delay (ms)

# Enlightenment hot edges: top-left, top-right, bottom-left, bottom-right, left, right, top, bottom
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
bind = Mod+c,              center-column
bind = Mod+q,              close
bind = Mod+F1,             show-hotkeys
bind = Mod+Shift+question, show-hotkeys
bind = Mod+Shift+r,        reload-config
bind = Mod+Shift+e,        quit
```

### Available Actions

| Action | Description |
| :--- | :--- |
| `spawn <command...>` | Launch shell command with `WAYLAND_DISPLAY` set to `scrollwm` |
| `focus-left` / `focus-right` | Focus adjacent column and glide camera smoothly |
| `focus-up` / `focus-down` | Focus stacked window in column, or glide to adjacent workspace at edge |
| `workspace-up` / `workspace-down` | Switch directly to workspace above/below |
| `move-left` / `move-right` | Reorder focused column left/right |
| `move-workspace-up` / `move-workspace-down` | Throw focused window to workspace above/below |
| `consume-window` / `expel-window` | Stack adjacent window into column / split focused window out to new column |
| `cycle-width` | Cycle focused column through configured `widths` presets |
| `center-column` | Center focused column in the viewport (ideal on ultrawides) |
| `toggle-overview` | Toggle Enlightenment-style Scale Windows overview |
| `close` | Gracefully close focused window |
| `show-hotkeys` | Show live keybindings overlay (dismissed by any key or click) |
| `reload-config` | Transactionally reload config (preserves active config on syntax error) |
| `quit` | Exit `scrollwm` cleanly |

## Roadmap

- **v0.1:** Minimal nested Wayland + Vulkan compositor, scrollable strip, spring camera, XDG config, hotkey overlay.
- **v0.2 (Current):** 2D dynamic workspaces, column stacking (`consume`/`expel`), big-screen `%`/`px` presets, `center-column`, zero-FBO Scale Windows Overview, Enlightenment hot edges.
- **v0.3:** Declarative Enlightenment "Remember" rules & sticky windows, `wlr-layer-shell`, compressed GPU DMA-BUF modifiers + `linux-drm-syncobj-v1`, fractional scaling protocol.
- **v0.4:** Bare-metal DRM/KMS + GBM + `libseat` + `libinput` backend, direct scanout, per-output VRR, multi-monitor strips, `xwayland-satellite`.
