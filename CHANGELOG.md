# Changelog

Notable highlights for each release of **wls-wm** (formerly `scrollwm`).

## v0.22.0 (2026-12-29)
- **Wave 1 — Critical Reliability, Explicit Sync & Signal Safety:**
  - Gated D-Bus/systemd session environment export and `graphical-session.target` start/stop strictly on bare-metal DRM sessions (`if (use_drm)` in `src/main.c`), preventing nested compositor launches from overwriting the host session's `WAYLAND_DISPLAY` or stopping the host's `graphical-session.target`.
  - Fixed DRM legacy `drmModeSetCrtc == 0` fallback buffer rotation (`back_idx = (idx + 1u) % DRM_FB_COUNT`) for both primary and secondary CRTCs (`src/backend_drm.c`), and hardened `on_seat_enable()` VT resume to restore `DRM_MODE_DPMS_ON`, schedule input rescan retries, and fall back to output reprobe if modeset fails.
  - Fixed Vulkan SHM staging upload overflow (`src/vk_render.c`): verified `prepare_frame_slot()`, recomputed `needed` after `flush_pending_uploads_sync()`, reallocated staging only when required, checked all Vulkan init `VkResult`s and oneshot command status, enforced `(stride % 4) == 0`, deduplicated shared DMA-BUF QFOT barriers via `last_barrier_frame_seq`, and triggered swapchain recreation on `vkQueueSubmit` errors.
  - Completed `linux-drm-syncobj-v1` release-point lifetime safety: transferred `pending_syncobj_release` onto `drm_scanout_slot` when a scanned-out `wl_buffer` is destroyed while `scanout_refs > 0` (`src/backend_drm.c`, `src/dmabuf.c`), and deferred unattached `prev_syncobj_rel` through `swm_vk_defer_buffer_release_ex(s->vk, NULL, prev_syncobj_rel)` (`src/wl_core.c`, `src/vk_render.c`).
  - Made `swm_spawn_cmd()` strictly async-signal-safe by assembling `child_envp` pre-fork and calling `execve("/bin/sh", ...)` (`src/main.c`).
  - Fixed remaining protocol & CLI edge cases: inert `wl_touch` resource in `seat_get_touch()`, session-lock pointer-focus clearing + duplicate `wl_keyboard.leave` guard + `swm_lock_surface_reconfigure()`, screencopy queuing during active direct scanout, stricter direct-scanout guards (2 ms acquire cap, no viewport/DnD/IME popups, matching CSD geometry), IME `kbd_grab` keymap reload broadcast + `ti_commit` cursor-rect popup update, JSON tail reservation in `swm_ipc_format_state()`, non-blocking nested host event dispatch, `swm_log` routing in `vk_render.c`/`backend_drm.c`, `wls-wm-msg -s` missing-arg validation + `--help` on `stdout` + `-V` alias, and `ALL_CFLAGS`/`ALL_LDFLAGS` + `-Wl,--as-needed` Makefile override safety.
- **Wave 2 — First-Run UX, Out-of-the-Box Themes & Suite Cohesion:**
  - Added `resolution = auto` as the default (picks DRM `DRM_MODE_TYPE_PREFERRED` on bare-metal TTY and `1280x720` nested), auto-loaded optional `~/.config/wls/theme.conf` before user config colors (with default color lines commented in `config.tty.conf`/`config.macbook.conf`), added `WLS_WM_VK_PREFER_DGPU`, and added optional `gsettings` dark/light desktop color-scheme sync to `extra/wls-theme`.
  - Polished the `Mod+F1` hotkey overlay (`src/overlay.c`, `src/vk_render.c`): pretty-labeled long spawn commands, capped width `<= 960px`, fixed `#000000` falsy checks, added luminance-aware pill contrast for light themes, themed the modal border with `focus_ring_color`, and displayed 1-based workspace numbers (`1..5`).
  - Exported `"scratchpad_count"` in `get-state` and `"sticky"`/`"scratchpad"` in `get-windows` (`src/ipc.c`); added default binds (`Mod+w`, `Mod+Shift+u`, `Mod+Ctrl+u`, `XF86AudioMicMute`, `Print`, `Shift+Print`); polished `extra/wls-window-switcher` with clean `[ws N]`/`[sticky]`/`[scratch]` labels without raw ID clutter; added `extra/wls-doctor` pre-flight environment diagnostics; updated `README.md`, `extra/PKGBUILD`, `extra/.SRCINFO`, and man pages.
- **Wave 3 — End-to-End Multi-Monitor & Expanded Test Hardening:**
  - Fixed `drm_apply_output_layout()` preserving `output_heads[]` across output switches, bypassed direct scanout when secondary CRTCs are active, synced per-CRTC workspaces from `output_heads[]`, and evaluated fullscreen per target workspace (`swm_layout_fullscreen_view_for_ws()`).
  - Added per-active-head `wl_output` globals (`swm_outputs_sync_globals()`), per-head `xdg-output-v1` geometry, per-output `wlr-layer-shell-v1` arrangement/rendering (so each monitor runs its own `wls-topbar` without cloning/stretching), `wlr-output-management-v1` mode switching, automatic secondary DRM output activation at startup (opt-out via `WLS_WM_NO_AUTO_MULTI_OUTPUT` or `output_rule`), and `output_rule = <NAME>, mode=WxH[@Hz], scale=S[, enabled=true|false]`.
  - Expanded unit, real-wire, CLI, and real Vulkan/Lavapipe render-pass + SHM staging upload tests (`tests/test_core.c`, `tests/test_wire.c`, `tests/test_msg.c`, `tests/test_vk_smoke.c`) and aligned CI/release workflows (`test-vk` + `wls-doctor`).

## v0.21.1 (2026-12-28)
- **Vulkan Texture Retirement & Pending SHM Upload UAF Fix:**
  - Fixed a GPU use-after-free in `swm_vk_retire_texture()` (`src/vk_render.c`) that could cause `VK_ERROR_DEVICE_LOST` (and compositor exit) when a `wl_shm` client (such as `wls-term -e btop` exiting on `q`) committed a final frame and immediately closed before the next VBlank render.
  - Purged queued `vk->pending_uploads[]` entries targeting a retired `VkImage` before freeing, and tracked per-texture `retire_fence_mask` across all unsignaled primary frame fences (preferring `last_rendered_frame_idx`) plus multi-CRTC secondary targets before destroying textures.
  - Cleared `text_input` focus in `detach_view_from_server()` (`src/xdg_shell.c`) when closing the last mapped view, and added `test_vk_retire_slot_and_fence_mask()` regression coverage (`tests/test_core.c`).
- **CI Portability:**
  - Used portable `xdg_positioner` enum bounds for `wayland-scanner < 1.23` (`src/xdg_shell.c`) and excluded `ld-linux-aarch64.so.1` / `libgcc_s.so.1` from the aarch64 non-core `DT_NEEDED` count.

## v0.21.0 (2026-12-27)
- **Simultaneous Multi-CRTC DRM/KMS & Shared Single-`VkDevice` Multi-Output:**
  - Added simultaneous multi-monitor DRM/KMS rendering (`src/backend_drm.c`, `src/output_mgmt.c`, `src/vk_render.c`) using per-output scanout targets on the single primary `VkDevice` (`swm_vk_add_drm_target`/`swm_vk_remove_drm_target`/`swm_vk_render_drm_target`, zero cross-device handle UB, dedicated per-target command buffers and fences).
  - Added per-output workspace focus, `focus-output <next|prev|name>` and `move-to-output <next|prev|name>` actions, secondary CRTC hotplug teardown, CRTC exclusion and primary-promotion collision guards, secondary DPMS power off/on, transactional `wlr-output-management-v1` rollback (including `vrr_mode` and deferred scale persistence), and additive `"outputs":[...]` array in `get-state` JSON.
- **Vulkan, DRM & Syncobj Resilience and Zero-Wakeup Idle Hygiene:**
  - Replaced unbounded Vulkan waits with 2 s timeouts (`VK_ERROR_DEVICE_LOST` / `VK_ERROR_SURFACE_LOST_KHR` / `VK_TIMEOUT` diagnostics and clean CRTC/libseat shutdown unwind), added exponential present retry backoff (`2 ms -> ... -> 100 ms`), non-blocking DRM hotplug (`drmModeGetConnectorCurrent()` outside `HOTPLUG=1`), full modeset recovery on output reconnect, and atomic KMS re-try on VT resume.
  - Added bounded 2 ms per-frame explicit-sync acquire in `barrier_dmabuf_surfaces()` with non-blocking timeline polling, one-shot 16 ms deferred `wl_buffer.release` poll timer (`0` idle wakeups when drained), idle GPU staging/readback memory reclamation (with `staging_used_in_frame` tracking to prevent active SHM thrash), and `0`-wakeup idle-notifier timer pause while idle inhibitors are active.
- **Shared Suite Contracts, Themes, Multi-Scratchpad & Ergonomics:**
  - Aligned default dark palette (`#14171E` / `#DCE3F0` / `#7FC8FF` / `#7A8599` / `#2C3444`), unified boolean parser (`true|false|on|off|yes|no|1|0`), `SIGHUP` atomic config reload (with XKB validation-before-commit, live `output_hz` preservation, >1023 B line warnings, and cumulative read-byte caps), `--check-config`, structured `swm_log` (`WLS_WM_LOG` + `--log <path>`), and `get-diagnostics` IPC action.
  - Added `theme = <path>` single-depth include (`~/.config/wls/theme.conf` with post-`theme` key overrides) and POSIX `extra/wls-theme` switcher (`dark`, `light`, `<file>`, `--status`; signals `HUP`/`HUP`/`USR1`).
  - Upgraded scratchpad to a 16-slot cycling ring (`toggle-scratchpad`, `scratchpad-add`, `scratchpad-next`, `unscratchpad`), added `extra/wls-window-switcher` (POSIX quote/escape-aware JSON `awk` scanner), split `config.tty.conf` and `config.macbook.conf`, and added non-blocking `graphical-session.target` systemd lifecycle integration.
- **Security Hardening & Expanded Verification:**
  - Installed async-signal-safe fatal signal handler (`SIGSEGV`/`SIGABRT`/`SIGBUS`/`SIGFPE`, unblocking `sig` before `raise(sig)` for core dumps) and fixed startup failure cleanup unwind.
  - Hardened `swm_log` against control-char/ANSI/CRLF log injection + `O_NOFOLLOW`/`S_ISREG` log open, added bounded 64 KiB per-client IPC write queues, hardened `wls-wm-msg` with 3 s socket timeouts, exit `2` on `"ok":false`, newline-smuggling rejection, and premature-EOF exit `1`, and enforced per-client caps (`SWM_MAX_SURFACES_PER_CLIENT = 256`, `SWM_MAX_DMABUFS_PER_CLIENT = 256`).
  - Added real CLI wire tests (`tests/test_msg.c`), headless Vulkan/Lavapipe SPIR-V smoke tests (`tests/test_vk_smoke.c`, `make test-vk`), and CI enforcement of `DT_NEEDED <= 8`, `test_core_soak`, `shellcheck`, and `groff`.

## v0.20.1 (2026-12-26)
- **Security, Explicit Sync, Atomic KMS & Vulkan Hardening:**
  - Fixed shutdown teardown ordering (`wl_display_destroy_clients()` before `swm_vk_destroy()` and `backend->destroy()`) and eliminated cached closed-FD ioctls in `src/syncobj.c`.
  - Advertised `wp_linux_drm_syncobj_manager_v1` only when a DRM device with `DRM_CAP_SYNCOBJ_TIMELINE` is active (preventing nested-mode client deadlocks), closed imported timeline FDs immediately after `drmSyncobjFDToHandle` with a 1,024-timeline cap, waited on acquire points before Vulkan sampling and direct scanout, and deferred release-point signaling until Vulkan fence / KMS scanout retirement.
  - Queried `vkGetPhysicalDeviceExternalSemaphoreProperties` for `SYNC_FD` export support before creating `drm_sync_sem[]`, recreated `drm_sync_sem[fi]` on `get_sem_fd` failure, fixed `swm_vk_defer_buffer_release()` to track `last_rendered_frame_idx` with non-blocking VBlank polling (`swm_vk_poll_releases()`), used `VK_IMAGE_LAYOUT_PREINITIALIZED` + `im_popup` barriers + matching `FOREIGN_EXT` scanout acquire/release barriers, and validated DMA-BUF plane counts and linear strides.
  - Hardened atomic KMS in `src/backend_drm.c`: captured `errno` before `drmModeAtomicFree()`, polled `in_fence_fd` before legacy `drmModePageFlip`/`drmModeSetCrtc` fallbacks, waited on the last DRM frame on `EBUSY`, matched `pl->crtc_id == drm->crtc_id` after initial `drmModeSetCrtc`, and used non-blocking `drmModeGetConnectorCurrent()` during output switching.
  - Made `wlr-output-management-v1` `apply` transactional and session-lock-aware (blocking locked/multi-head/unsupported-mode changes cleanly, syncing VRR & `swm_layer_arrange()`, capping head lists, destroying finished v1/v2 head/mode resources, rejecting stale `-1` mode bindings, and reporting `INVALID_SCALE` only for `<= 0`).
  - Enforced `xdg-output-unstable-v1` v3 `wl_output.done` ordering with destroy-listener safety, rejected unrenderable `NV12`/`P010` DMA-BUFs while keeping multi-plane compressed RGB (CCS/DCC), returned `ALREADY_USED` on reused `params_add`, and cached the sealed DMA-BUF format-table `memfd`.

## v0.20.0 (2026-12-26)
- **Tier 3 Strategic Atomic KMS, Explicit Sync, Multi-Output Management & Multi-Plane DMA-BUF (25 Wayland Protocols):**
  - **Explicit Synchronization (`linux-drm-syncobj-v1`):** Vendored `protocols/linux-drm-syncobj-v1.xml` and implemented `src/syncobj.c` (`wp_linux_drm_syncobj_manager_v1`, refcounted `wp_linux_drm_syncobj_timeline_v1`, and double-buffered `wp_linux_drm_syncobj_surface_v1` with full spec error validation and `drmSyncobjTimelineSignal()` release signaling).
  - **Atomic DRM/KMS + `IN_FENCE_FD`:** Enabled `DRM_CLIENT_CAP_ATOMIC` in `src/backend_drm.c` (opt-out via `WLS_WM_LEGACY_DRM=1`) with primary-plane `FB_ID`/`IN_FENCE_FD` discovery, non-blocking `drmModeAtomicCommit()` + `VK_KHR_external_semaphore_fd` (`SYNC_FD`) export in `swm_vk_render_drm_frame_ex()`, and automatic fallback to legacy `drmModePageFlip()`.
  - **Multi-Output Management (`wlr-output-management-unstable-v1` v4):** Vendored `protocols/wlr-output-management-unstable-v1.xml` and implemented `src/output_mgmt.c` (`zwlr_output_manager_v1`, heads, modes, `test`/`apply`/stale-serial `cancelled`), populated all connected DRM connectors into `s->output_heads[]` on init/hotplug/switch, and forwarded head logical `(x, y)` positions to `zxdg_output_v1`.
  - **Multi-Plane DMA-BUF (`NV12` / `P010` / Intel CCS / AMD DCC):** Extended `src/dmabuf.c` and `src/vk_render.c` to validate up to `SWM_MAX_DMABUF_PLANES` (4) planes, advertise multi-plane modifiers, and build full per-plane `VkSubresourceLayout` arrays for `VkImageDrmFormatModifierExplicitCreateInfoEXT`.
  - **Expanded Real-Wire + ASan/UBSan/LSan Coverage:** Added real-wire integration tests for multi-plane DMA-BUF, `linux-drm-syncobj-v1`, and `wlr-output-management-v1` in `tests/test_wire.c` (and `test_wire_soak`) while preserving the strict 8-library runtime ceiling.

## v0.19.0 (2026-12-26)
- **Tier 2 Modularization, Wayland Protocol Completeness & Real-Wire Testing:**
  - **Modular Architecture:** Extracted unified action dispatcher, compositor key handler, hot-edge dwell logic, and Mod-drag helpers into `src/actions.c` (cutting `src/backend_nested.c` by 46% and removing duplicated DRM/nested code); unified action-name lookup via `swm_parse_action_name()` across `src/config.c` and `src/main.c`; split `ext-session-lock-v1` (`src/session_lock.c`) and `wlr-screencopy-unstable-v1` (`src/screencopy.c`) out of `src/protocols_ext.c`; removed file-scoped `g_server_ref` from `src/wl_core.c`; moved viewport/layout sync out of `record_scene_pass()` in `src/vk_render.c`.
  - **`xdg-output-unstable-v1` (23rd protocol):** Vendored `protocols/xdg-output-unstable-v1.xml` and implemented `zxdg_output_manager_v1` / `zxdg_output_v1` with live logical-size broadcasts on output/scale changes (fixes `slurp` under fractional scaling).
  - **Complete Wayland & IME Semantics:** Implemented `input-method-v2` keyboard grab key/modifier forwarding and `zwp_input_popup_surface_v2` role/positioning/rendering; wired `zwlr_layer_surface_v1.get_popup` for layer-shell dropdown menus; implemented `wl_region` tracking for `set_opaque_region` (unlocking `pipeline_opaque` on opaque ARGB8888 clients) and `set_input_region` (click-through layer-shell overlays); double-buffered `wp_viewport` (`set_source` UV cropping + `set_destination`) and `xdg_surface.set_window_geometry`; wired `xdg_toplevel` `min/max_size` and edge-aware interactive resize; added fence-deferred `wl_buffer.release` for GPU-sampled DMA-BUFs (`swm_vk_defer_buffer_release`).
  - **Real-Wire Protocol Test Suite:** Added `tests/test_wire.c` (`build/test_wire` & ASan+UBSan+LSan `build/test_wire_soak`, integrated into `make test` and `make soak`) exercising real `wl_core.c`, `xdg_shell.c`, `layer_shell.c`, `dmabuf.c`, `actions.c`, `viewporter`, `xdg-output-v1`, and `input-method-v2` over `socketpair` with 0 leaks.

## v0.18.2 (2026-12-26)
- **Tier 1 Security, Reliability & Integration Hardening:**
  - Hardened `wls-wm-msg` build in `Makefile` (`MSG_CFLAGS`/`MSG_LDFLAGS` with stack-protector, `_FORTIFY_SOURCE=2`, PIE, RELRO), collapsed protocol rules to 3 pattern rules + `-MMD -MP`, and added `connect()` stale-socket probing + `EINTR`-safe write loop in `src/wls_wm_msg.c`.
  - Fixed Vulkan `vkAcquireNextImageKHR` error handling and `vkQueueSubmit` fence recovery in `src/vk_render.c`, derived `VK_MAKE_VERSION` from `SWM_VERSION_*`, and added `F_SEAL_WRITE` to DMA-BUF format-table `memfd`.
  - Fixed session-lock crash recovery (`lock_mgr_lock` now allows a replacement locker when `session_lock_active && !session_lock_res`).
  - Hardened IPC (`src/ipc.c`, `src/main.c`): UTF-8 boundary-safe string truncation, floating views included in per-workspace `urgent`, `"focused"` + `"title"` serialized last (mitigating flat-parser spoofing), `32 KiB` `get-windows` buffer, strict `*end != '\0'` on `focus-workspace`, popup dismissal on workspace switches, and `{"ok":false}` when locked.
  - Gated horizontal-scroll strip panning behind `Mod` (or overview/background) so applications retain normal horizontal scrolling.
  - Synced docs/manpage/`BENCHMARKS.md` versions, added `WLS_WM_SYNC_SUBMIT=0` correction, added manpage/`DT_NEEDED`/`build/bench` checks to CI, and stripped release binaries in `release.yml`.

## v0.18.1 (2026-12-19)
- **Phase 3 Release Checksum Automation:** Updated `.github/workflows/release.yml` to compute the real tag-tarball SHA-256 checksum and attach an AUR-ready `PKGBUILD` to GitHub Releases.

## v0.18.0 (2026-12-19)
- **Phase 2 Ergonomics & Benchmarks:**
  - Added `q` and `Space` exit/confirm bindings to Scale Windows Overview keyboard navigation in `swm_handle_compositor_key()`.
  - Added `swm_config_load_file()` benchmark to `tests/bench.c`.

## v0.17.5 (2026-12-19)
- **Phase 1 Security, Performance & Integration Quick Wins:**
  - Hardened `Makefile` to preserve environment `CFLAGS`/`LDFLAGS` with `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, and `-Wl,-z,relro,-z,now`.
  - Hardened `swm_config_load_file()` (`open(O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)` + `fstat` `S_ISREG` + 1 MiB cap), sealed DMA-BUF format-table `memfd` (`F_ADD_SEALS`), and added `SOCK_CLOEXEC` in `wls-wm-msg`.
  - Emitted per-workspace `"urgent":true|false` in `swm_ipc_format_state()` so `wls-topbar` lights up urgent workspace pills.
  - Added configurable `gap` (`0..64`) and `corner_radius` (`0..32`, `0` enables the opaque non-blending Vulkan pipeline), and upgraded `swm_overlay_rebuild()` to a 2-column layout when `bind_count > 24`.

## v0.17.4 (2026-12-19)
- **Integration & Product Readiness Polish:**
  - Added `wireplumber`, `brightnessctl`, and `xdg-utils` to `extra/PKGBUILD` `optdepends` (and `.SRCINFO`) to match default keybinds in `config.conf`.
  - Updated `config.conf` header and documented avoiding duplicate `wls-topbar` launches alongside `wls-topbar.service`.
  - Added CI version-parity check across `src/server.h`, `src/wls_wm_msg.c`, `extra/PKGBUILD`, and `extra/.SRCINFO`.

## v0.17.3 (2026-12-15)
- **Post-Suspend Display & Input Recovery:**
  - Added a 500 ms page-flip watchdog timer (armed only while a `drmModePageFlip` is in flight; zero idle wakeups) so an in-flight flip dropped by the kernel across S3 suspend (e.g., right after `before-sleep 'swaylock -f'`) automatically restores the CRTC, HW cursor, and redraw pacing instead of freezing on a static frame.
  - Replaced separate remove/add mutations in `on_inotify_event` and `on_uevent` with idempotent `reconcile_li_device_path()` based on live `stat()` `(st_dev, st_ino, st_rdev)`, eliminating stale queued `remove`/`add` ordering races across `inotify` and `NETLINK_KOBJECT_UEVENT` on thaw.
  - Cleared `page_flip_pending` in `drm_set_output_power(true)`, enabled unconditional input wake when `drm->output_off` is true, and switched `swm_input_evdev_name_valid()` from `memcmp` to `strncmp`.

## v0.17.2 (2026-12-15)
- **DRM Input Hotplug & Suspend/Resume Recovery:** Fixed touchpad and keyboard loss after sleep/hibernate or USB/Bluetooth reconnect when a `/dev/input/eventN` device re-enumerates under the same path (e.g., Apple T2 `apple-bce` VHCI trackpad/keyboard, USB docks, KVM switches).
  - Tracked `(st_dev, st_ino, st_rdev)` in `struct li_dev_entry` and called `libinput_path_remove_device()` on removal/replacement (preventing stale path-dedup hits and `li_devs[]` slot/fd leaks).
  - Expanded `/dev/input` `inotify` watch to `IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB`, added `SUBSYSTEM=input` handling to the existing `NETLINK_KOBJECT_UEVENT` listener, pruned stale device nodes before `libinput_resume()` on VT switch, drained synthetic key-release events immediately after removal, and added a bounded 200 ms rescan retry for `devtmpfs`/`udevd` race windows (zero new dependencies).
  - Bumped `SWM_VERSION` and `WLS_WM_MSG_VERSION` to `0.17.2`.

## v0.17.1 (2026-12-15)
- **Final Audit Hardening & Benchmarks:** Restored safe default fence synchronization before `drmModePageFlip` (`WLS_WM_SYNC_SUBMIT=0` explicit opt-out), deduplicated repeated invalid `xdg_activation_v1` urgent redraws, gated `focus_follows_mouse` on `!layer_kb_focus`, and added `tests/bench.c` (`make bench`) + `BENCHMARKS.md`.

## v0.17.0 (2026-12-15)
- **Deep GPU & Power Optimization:**
  - **Single-Plane Tiled GBM Scanout BOs with Linear Fallback:** `alloc_scanout_fb_set()` now prefers single-plane tiled GBM scanout buffers (`GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING`) verified with `gbm_bo_get_plane_count(bo) == 1` and `drmModeAddFB2WithModifiers()`, reducing GPU memory bandwidth and power consumption on bare-metal DRM/KMS. Automatically falls back to `GBM_BO_USE_LINEAR` if tiled allocation, modifier FB creation, or Vulkan import (`VK_EXT_image_drm_format_modifier`) fails, or when `WLS_WM_LINEAR_SCANOUT` is set.
  - **Non-Blending Opaque Vulkan Pipeline:** Added `pipeline_opaque` (`blendEnable = VK_FALSE`) sharing `pipe_layout` and shaders, dynamically bound for opaque unrounded surface draws (`is_opaque && radius <= 0 && mode == 0`) with bound-pipeline tracking to skip redundant `vkCmdBindPipeline()` calls and eliminate ROP read-modify-write bandwidth.
  - **Non-Blocking DRM Frame Pipelining:** Removed the per-frame synchronous `vkWaitForFences()` stall after `vkQueueSubmit()` in `swm_vk_render_drm_frame()` when `VK_EXT_queue_family_foreign` is available (relying on `prepare_frame_slot()` 2-frame slot fencing and implicit DMA-BUF reservation sync on `drmModePageFlip()`, with `WLS_WM_SYNC_SUBMIT=1` opt-in for quirky drivers), while preserving explicit frame-fence synchronization and foreign-queue ownership handoff in `swm_vk_readback_region()`.
  - **Deferred DMA-BUF Initial Layout Transition:** Replaced the synchronous `end_oneshot_cmd()` (`vkQueueWaitIdle()`) inside `swm_vk_import_dmabuf()` with a per-texture `needs_initial_layout` flag that performs the `UNDEFINED -> SHADER_READ_ONLY_OPTIMAL` transition inside `barrier_dmabuf_surfaces()` on the next frame's command buffer.

## v0.16.0 (2026-12-15)
- **Daily-Driver Ergonomics Polish:**
  - **Interactive Keyboard Layout Switching (`switch-kb-layout`):** Added `SWM_ACT_SWITCH_KB_LAYOUT` (`switch-kb-layout`) for keybindings and IPC (`wls-wm-msg action switch-kb-layout`), cycling XKB layout groups (`mods_group`), updating `xkb_state`, broadcasting modifiers to clients, and refreshing IPC `kb_layout`.
  - **Urgent / Attention State:** Unfocused `xdg_activation_v1.activate` requests now mark the target window `urgent = true` (cleared when the window receives keyboard focus), render a distinct amber/coral urgent focus-ring tint in Vulkan, and emit `"urgent":true|false` in IPC `get-state` and per-window `get-windows`.
  - **Stable Window IDs, `focus-window`, MRU `focus-previous`, & Scratchpad:** Assigned monotonically increasing `uint32_t id` to every window, emitted `"id"` in `get-windows`, added IPC `action focus-window <id>` (switching workspaces & revealing the window), added MRU `focus-previous` (UAF-safe `prev_keyboard_focus`), and added `toggle-scratchpad` for a dedicated floating sticky scratchpad window.
  - **Per-Output Scale Memory:** Remembered up to 8 `(connector_name, scale)` pairs across `output-scale` and `switch-output`, automatically restoring each display's HiDPI scale when switching back to it.
  - **Opt-in `focus_follows_mouse`, Theme Colors & CLI Flags:** Added `focus_follows_mouse = true|false` (default `false`), configurable `background_color = #RRGGBB` (default `#111318`) and `focus_ring_color = #RRGGBB` (default `#66B3FF`), plus `-h`/`--help` and `-v`/`--version` (`wls-wm 0.16.0` and `wls-wm-msg 0.16.0`).

## v0.15.0 (2026-12-15)
- **Automated ASan + UBSan Soak & Stress Suite (`make soak`):**
  - Added `tests/test_soak.c` and the `make soak` target compiling with `-fsanitize=address,undefined -fno-omit-frame-pointer` and running with LeakSanitizer + UBSan `halt_on_error=1`.
  - Exercises 500× window open/map/focus/resize/maximize/fullscreen/float/sticky/close + workspace switching & dynamic pruning cycles, 200× `output-scale` (`0.5..4.0`) + cursor re-rasterization & SHM cursor upload cycles (including extreme sizes/hotspots), 200× real-wire `ext-session-lock-v1` lock/unlock/crash-lock cycles (verifying fail-closed lock state, DnD cancellation, `wlr-screencopy-v1` failure, and IME deactivation), 200× Unix socket IPC bursts (`get-state`, `get-windows`, `subscribe`, `action`) + malformed/oversized payloads, 200× valid/invalid config reload cycles, and edge-case stress on `swm_screencopy_can_queue`, `swm_screencopy_blend_cursor`, `swm_text_input_clamp_offset`, and `swm_pacing_schedule_redraw` deferred/wake cycles.
- **Soak-Uncovered Fixes:**
  - Fixed redundant trailing empty workspace retention in `maintain_dynamic_workspaces()` (`src/layout.c`) when the active workspace becomes empty while an empty trailing workspace already follows it.
  - Fixed 32-bit signed integer overflow UB in `swm_screencopy_blend_cursor()` (`src/protocols_ext.c`) by promoting relative cursor-to-capture coordinate and stride math to 64-bit (`int64_t` / `uint64_t`).

## v0.14.1 (2026-12-15)
- **Security Hardening:**
  - Capped `zwlr_screencopy_manager_v1` `copy_with_damage` queue to `SWM_MAX_SCREENCOPY_PENDING` (16), failing excess frames cleanly to prevent compositor freeze/DoS.
  - Hardened `wl_data_offer` DnD lifecycle: tracked `dropped` state, detached un-dropped DnD offers on pointer leave/cancel/destroy, restricted `offer.receive()` to active or dropped offers, and rejected `offer.finish()` on un-dropped offers with `WL_DATA_OFFER_ERROR_INVALID_FINISH`.
  - Validated `pressed_buttons > 0` and `serial == last_ptr_button_serial` (plus exact `pointer_focus == view` for move/resize) in `wl_data_device.start_drag`, `xdg_toplevel.move`, and `xdg_toplevel.resize`; reset `pressed_buttons` on VT `disable_seat`.
  - Clamped `zwp_text_input_v3` `surrounding_cursor`/`surrounding_anchor` to `strlen(surrounding_text)`, failed closed at depth 64 in `xdg_toplevel.set_parent`, verified kernel sender (`nl_pid == 0`) via `recvfrom()` in DRM netlink uevent handling, and cancelled forwarded pointer gestures on `disable_seat`.
- **Performance Optimizations:**
  - Preserved and accumulated partial damage rects across deferred SHM flushes (`swm_surfaces_flush_deferred_shm`) instead of forcing full-surface uploads.
  - Optimized `swm_vk_readback_region()` to prefer `HOST_VISIBLE | HOST_CACHED` memory (with `vkInvalidateMappedMemoryRanges`), use 32-bit word swizzle for R/B swap, drop redundant pre-copy `vkQueueWaitIdle()`, and bypass DRM direct scanout while `screencopy_pending` is non-empty.
  - Gated the global DMA-BUF `VkMemoryBarrier` on `!has_foreign_queue_ext && any_dmabuf`, bypassed `sd_rounded_box()` in `quad.frag` for unrounded textured quads, and avoided `malloc`/`free` churn in `ti_set_surrounding_text()` when no IME is active.

## v0.14.0 (2026-12-14)
- **Data Control Protocol (`zwlr_data_control_manager_v1` v2):** Added background clipboard & primary-selection access (`wl-copy`, `wl-paste`, `cliphist`, `wl-clip-persist`) with full bidirectional interoperability with `wl_data_device` and `zwp_primary_selection_v1`, `SWM_MAX_MIME_LEN` enforcement, and strict session-lock gating (zero clipboard leaks while locked).
- **Screencopy Damage-Pacing & Cursor Overlay (`zwlr_screencopy_manager_v1` v3):** Queued `copy_with_damage` frames on `screencopy_pending` and completed readback after the next presented frame in `render_and_pace()` (eliminating busy-spin in `xdg-desktop-portal-wlr`/`wf-recorder`), immediately failing pending frames on session lock; added bounds-clipped ARGB8888 `overlay_cursor` alpha-blending onto captured SHM buffers.
- **Touchpad Kinetic Scroll (`wl_seat` v8) & Pointer Gestures (`zwp_pointer_gestures_v1` v3):** Bumped `wl_seat` to v8 (`axis_source`, `axis_stop`, `axis_discrete`, `axis_value120`) with libinput `WHEEL`/`FINGER`/`CONTINUOUS` source detection and finger-lift `axis_stop` for smooth kinetic scrolling in Firefox/Chromium/GTK; added `zwp_pointer_gestures_v1` forwarding pinch, hold, and non-compositor swipe gestures (session-lock gated).
- **IME / Text Input (`zwp_text_input_manager_v3` + `zwp_input_method_manager_v2`):** Implemented modular `src/text_input.c` for `fcitx5`/`ibus` CJK & dead-key composition with keyboard-focus `enter`/`leave`, double-buffered commit relay, single-IME seat enforcement (`unavailable` to concurrent clients), and immediate IME deactivation on session lock.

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
