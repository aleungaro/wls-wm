# Changelog

Notable highlights for each release of **wls-wm** (formerly `scrollwm`).

## v0.13.0 (2026-12-14)
- **Idle-Wake & VT-Resume Freeze Fix:** Tracked `frame_timer_armed` so redraws and frame callbacks latched while `present_deferred` (DPMS off or inactive VT) always arm the frame timer on wake; cleared stale `page_flip_pending`/`host_frame_pending` and restored the HW cursor on DPMS power-on and CRTC fallback; added input auto-wake if `swayidle` is not connected.
- **D-Bus & systemd Activation Environment:** Exported `XDG_CURRENT_DESKTOP=wls-wm`, `XDG_SESSION_TYPE=wayland`, `WAYLAND_DISPLAY`, and `WLS_WM_SOCKET` to `dbus-update-activation-environment --systemd` at startup before autostart (zero new dependencies).
- **VT-Switch & Suspend Reliability:** Reset depressed/latched XKB modifiers (`swm_seat_reset_modifiers`), cleared backend modifier state, and cancelled active drags, DnD, and swipe gestures on `disable_seat`; added `before-sleep 'swaylock -f'` to `config.tty.conf`.
- **CSD Interactive Move/Resize & Modal Parenting:** Implemented `xdg_toplevel.move`, `xdg_toplevel.resize`, and `xdg_toplevel.set_parent` (auto-floating modal/child dialogs centered over their parent and clamped to the viewport, with UAF-safe parent cleanup on view destroy).

## v0.12.1 (2026-12-14)
- **Default Media & Brightness Keybinds:** Enabled `XF86MonBrightnessUp`/`Down` (`brightnessctl -c backlight` + `pkill -USR1 wls-topbar`) and `XF86AudioRaiseVolume`/`LowerVolume`/`Mute` (`wpctl` + `pkill -USR1 wls-topbar`) by default across all configs.

## v0.12.0 (2026-12-14)
- **Rebranded to `wls-wm`:** Clean rename across compositor binary (`wls-wm`), IPC CLI (`wls-wm-msg`), socket/config env vars (`$WLS_WM_SOCKET`, `$WLS_WM_CONFIG`, `$WLS_WM_DEBUG_INPUT`, `$WLS_WM_VK_VALIDATION`), companion bar (`wls-topbar`), and default terminal (`wls-term`).
- **Release & Packaging Readiness:** Added MIT `LICENSE`, `CHANGELOG.md`, `wls-wm(1)` and `wls-wm-msg(1)` man pages, `wls-wm.desktop` Wayland session file, `Makefile` `install`/`uninstall` targets, Arch Linux `extra/PKGBUILD` + `extra/.SRCINFO`, and GitHub Actions CI.

## v0.11.0
- **Live HiDPI & Multi-Output Support:** Added live `output-scale <f>` (`0.5..4.0`) with instant fractional-scale, `wl_output`, layout, and cursor updates; live DRM `switch-output [name]` without dropping Vulkan textures; and `NETLINK_KOBJECT_UEVENT` hotplug disconnect failover.

## v0.10.0
- **Screencopy & Drag-and-Drop:** Implemented `zwlr_screencopy_manager_v1` (v3) for `grim`/`slurp` screenshots and `wl_data_device.start_drag` drag-and-drop support.

## v0.9.0
- **Input & IPC Expansion:** Added configurable XKB layout/variant/options and key repeat rate/delay, direct workspace/column index bindings (`focus-workspace`, `move-to-workspace`, `focus-column`), and IPC `get-windows`.

## v0.8 – v0.8.2
- **Extended Wayland Protocols (`v0.8` – `v0.8.1`):** Added `idle-inhibit-v1`, `xdg-shell` v6 suspended state, `linux-dmabuf-v1` v4 feedback, `wp_cursor_shape_v1` dynamic cursor shapes, `wl_pointer.set_cursor`, `xdg-activation-v1`, and `primary-selection-v1`.
- **Security & Power Hardening (`v0.8.2`):** Hardened session-lock input/IPC gating, clipboard/activation focus checks, and idle frame-pacing power optimizations.

## v0.7 – v0.7.5
- **Idle, Session Lock & Gestures:** Added `ext-idle-notify-v1`, DRM DPMS `output-off`/`output-on`, `ext-session-lock-v1` + `wl_output` v4 (`swaylock`), GPU selection matching the active DRM KMS card via `VK_EXT_physical_device_drm`, and Niri-style 3/4-finger touchpad swipe gestures on TTY.

## v0.6 – v0.6.2
- **Browser Readiness & Audit Hardening:** Added clipboard (`wl_data_device_manager` v3), subsurfaces, `xdg_popup` trees, `wl_surface.enter`, `Y_INVERT` DMA-BUF handling, CSD cropping, and multi-pass audit fixes across scanout refs, SHM damage, signal masks, and pacing.

## v0.5 – v0.5.2
- **IPC & Autostart:** Added `0600` peer-UID-verified Unix socket NDJSON IPC (`get-state`, `subscribe`, `action`), `wls-wm-msg` CLI, `exec` autostart, composite `mod = super+ctrl`, TTY/nested config templates, and input debug logging.

## v0.4
- **Bare-Metal DRM/KMS Backend:** Added direct TTY execution via DRM/KMS + GBM + `libseat` + `libinput` + headless Vulkan, `Ctrl+Alt+F1..F12` VT switching, 64×64 hardware cursor, zero-copy fullscreen Direct Scanout, and Adaptive Sync (VRR).

## v0.3 – v0.3.1
- **Enlightenment Ergonomics & Hardening:** Added `wlr-layer-shell-v1` shelves, Remember window rules (`rule = ...`), floating & sticky PiP windows, fractional HiDPI (`wp_fractional_scale_v1` + `wp_viewporter`), maximize/fullscreen/incremental resize, and initial security/performance hardening.

## v0.2
- **2D Spatial Canvas:** Added dynamic vertical workspaces, big-screen `%`/`px` column width presets, vertical column stacking, zero-FBO Scale Windows Overview, and hot corners/edges.

## v0.1
- Initial minimal C11 + Vulkan scrollable-tiling Wayland compositor with critically damped spring camera.
