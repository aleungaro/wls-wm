# wls-wm v0.18.2 Performance Benchmarks

Reproducible performance and footprint measurements for **`wls-wm` (Wayland Simple Window Manager) `v0.18.2`**, measured directly against the production C11 modules compiled with `-O2` and zero external benchmark dependencies (`tests/bench.c`).

---

## 1. Environment & Build Configuration

| Property | Value |
| :--- | :--- |
| **Version** | `wls-wm v0.18.2` |
| **CPU** | Intel(R) Core(TM) i7-9750H CPU @ 2.60 GHz (6 cores / 12 threads, 0.80–4.50 GHz) |
| **Architecture** | `x86_64` |
| **Kernel** | `Linux 7.3.4-arch1-Watanare-DHH-Is-A-Fascist-T2-2-t2` |
| **Compiler** | `gcc (GCC) 16.2.1 20260810` |
| **Build Flags** | `-std=c11 -O2 -g -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L` |
| **Benchmark Harness** | Standalone `build/bench` (`tests/bench.c`, `CLOCK_MONOTONIC`, zero extra dependencies) |

### Methodology

- All micro-benchmarks run inside `build/bench` (`make bench`), compiled with the exact `-O2` optimization flags used by `build/wls-wm` and zero sanitizer or test-framework overhead.
- Timings use `clock_gettime(CLOCK_MONOTONIC, ...)` after explicit warmup passes, collecting `400–1,000` timed samples per benchmark (batched for sub-microsecond operations so timer call overhead stays negligible).
- Results report **median**, **mean**, **min**, and **p99** across all samples; `volatile` sinks (`g_sink_u64`, `g_sink_f64`) prevent dead-code elimination under `-O2`.
- Binary sizes and ELF sections were measured on `build/wls-wm` and `build/wls-wm-msg` produced by `make all`, with stripped sizes measured via `strip` on temporary copies.

---

## 2. Binary Footprint & Dynamic Linkage

### ELF Size Breakdown

| Binary | Unstripped (`-O2 -g`) | Stripped (`strip`) | `size` `.text` | `size` `.data` | `size` `.bss` | `size` Total (`dec`) | Direct `DT_NEEDED` (non-`libc`/`libm`) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **`build/wls-wm`** | `1,562,664 B` (`1.49 MiB`) | **`378,568 B`** (`369.7 KiB`) | `338,420 B` | `27,912 B` | `24 B` | **`366,356 B`** (`357.8 KiB`) | **`8`** |
| **`build/wls-wm-msg`** | `28,688 B` (`28.0 KiB`) | **`14,664 B`** (`14.3 KiB`) | `6,845 B` | `776 B` | `48 B` | **`7,669 B`** (`7.5 KiB`) | **`0`** (`libc.so.6` only) |

### Direct `DT_NEEDED` Shared Libraries (`readelf -d build/wls-wm`)

- **8 direct runtime libraries (excluding `libc.so.6` and `libm.so.6`):**
  - `libwayland-server.so.0`
  - `libwayland-client.so.0`
  - `libxkbcommon.so.0`
  - `libvulkan.so.1`
  - `libdrm.so.2`
  - `libgbm.so.1`
  - `libseat.so.1`
  - `libinput.so.10`
- **Standard C / Math runtime:** `libc.so.6`, `libm.so.6`
- **Zero compositor frameworks or UI toolkits:** no `wlroots`, `Smithay`, `GTK`, `Qt`, `Cairo`, `Pango`, `FreeType`, or `libudev`.

---

## 3. Spring Physics, Layout Reflow & Hit-Testing

| Benchmark | Workload / Config | Median | Mean | Min | p99 | Throughput (Median) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| **Critically-damped spring (`swm_spring_step`)** | `stiffness=800`, `zeta=1.0`, `dt=1/120 s` (`500 × 2,000` ticks) | **`11.12 ns/tick`** | `11.16 ns` | `11.10 ns` | `12.21 ns` | **`89.91 M ticks/s`** |
| **Layout reflow (`swm_layout_recompute`)** | `10` windows, `2560×1440 @ 1.5×` (`400 × 64` calls) | **`0.179 µs/reflow`** | `0.179 µs` | `0.177 µs` | `0.180 µs` | `5.59 M reflows/s` |
| **Layout reflow (`swm_layout_recompute`)** | `50` windows, `2560×1440 @ 1.5×` (`400 × 64` calls) | **`0.794 µs/reflow`** | `0.797 µs` | `0.791 µs` | `0.834 µs` | `1.26 M reflows/s` |
| **Layout reflow (`swm_layout_recompute`)** | `100` windows, `2560×1440 @ 1.5×` (`400 × 64` calls) | **`1.556 µs/reflow`** | `1.561 µs` | `1.547 µs` | `1.606 µs` | `642.7 K reflows/s` |
| **Hit-testing (`swm_layout_view_at`)** | `50` windows, mid-strip queries (`500 × 1,000` queries) | **`53.34 ns/query`** | `53.44 ns` | `52.96 ns` | `55.66 ns` | **`18.75 M queries/s`** |

- `swm_layout_recompute` scales linearly at ~`15.5 ns/window` with full fractional pixel-grid snapping (`swm_snap_px` at `1.5×`), taking **`1.56 µs`** even with **100 windows** (`0.019%` of an `8.33 ms` 120 Hz frame budget).
- `swm_layout_view_at` resolves pointer hit-testing across **50 windows** in **`53.3 ns`** (`18.75 M queries/s`), leaving negligible overhead even for `8,000 Hz` polling mice.

---

## 4. IPC JSON Formatting & Live Unix Socket Latency

Measured with **50 mapped windows** in the active layout (realistic `app_id` and escaped `title` strings):

| Benchmark | Payload / Transport | Median | Mean | Min | p99 | Notes |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| **State JSON (`swm_ipc_format_state`)** | `514 B` NDJSON (`400 × 64` calls) | **`1.242 µs/format`** | `1.247 µs` | `1.237 µs` | `1.318 µs` | Stack-buffered, zero heap allocations |
| **Window list JSON (`swm_ipc_format_windows`)** | `50` windows, `8,482 B` NDJSON (`400 × 16` calls) | **`21.236 µs/format`** | `21.312 µs` | `20.652 µs` | `23.659 µs` | Full JSON string escaping for all 50 windows |
| **Live socket `get-state` RTT** | `AF_UNIX` `SOCK_STREAM` + `wl_event_loop_dispatch` (`1,000` samples) | **`5.972 µs/rtt`** | `6.130 µs` | `5.913 µs` | `9.124 µs` | Full kernel socket `write` → Wayland event loop → JSON format → `read` round-trip |

---

## 5. Cursor Rasterization & Screencopy Cursor Blending

| Benchmark | Workload / Buffer | Median | Mean | Min | p99 | Notes |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| **Built-in cursor raster (`swm_cursor_rasterize_shape`)** | `WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT` at `2×` into `64×64` ARGB8888 (`500 × 64`) | **`0.513 µs/op`** | `0.528 µs` | `0.504 µs` | `0.933 µs` | Zero-dependency built-in glyph rasterizer |
| **Screencopy cursor blend (`swm_screencopy_blend_cursor`)** | `2×` built-in arrow onto `1920×1080` ARGB8888 (`500 × 64`) | **`2.008 µs/op`** | `2.153 µs` | `1.902 µs` | `2.938 µs` | Fast-path skip on `alpha == 0` and direct store on `alpha == 255` |
| **Screencopy cursor blend (`swm_screencopy_blend_cursor`)** | Worst-case `64×64` semi-transparent (`alpha = 128` all `4,096` px) onto `1920×1080` (`500 × 64`) | **`16.187 µs/op`** | `16.390 µs` | `15.515 µs` | `20.208 µs` | Exercises full per-pixel premultiplied alpha blending across all `4,096` pixels |

---

## 6. Reproducing These Benchmarks

```bash
# Run the full micro-benchmark suite
make bench

# Build production binaries and inspect ELF section sizes + DT_NEEDED linkage
make all
size build/wls-wm build/wls-wm-msg
readelf -d build/wls-wm | grep NEEDED
readelf -d build/wls-wm-msg | grep NEEDED

# Check stripped binary sizes without modifying build/
cp build/wls-wm /tmp/wls-wm.strip && cp build/wls-wm-msg /tmp/wls-wm-msg.strip
strip /tmp/wls-wm.strip /tmp/wls-wm-msg.strip
stat -c "%n %s" build/wls-wm /tmp/wls-wm.strip build/wls-wm-msg /tmp/wls-wm-msg.strip
rm -f /tmp/wls-wm.strip /tmp/wls-wm-msg.strip
```
