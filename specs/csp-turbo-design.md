# CSP-Turbo Design Specification (Clean Performance Add-On & Feature Host)

- **Created:** `2026-12-06T04:58Z`
- **Target Binary:** `CLIPStudioPaint.exe` (`x86_64`, MSVC 14.29, SHA-256 `6a80a8ff77f1b58cfbab73af6b7b3319706e0a6cbbbc44e87f09845ff5a31946`, image base `0x140000000`)
- **Hard Boundaries:**
  - **Zero DRM/licensing interaction:** No licensing, activation, network, or copy-protection code is inspected, hooked, or altered.
  - **Zero on-disk modification of `CLIPStudioPaint.exe`:** Loaded purely through CSP's native `PlugIn\PAINT\*.dll` (`TriglavPluginCall`) mechanism. Removing one DLL completely restores stock CSP.
  - **Version-gated safety:** At load time, `CSP-Turbo` verifies the exact host executable SHA-256 (or exact byte patterns at each hook site). If CSP is ever updated to a new build, address-specific performance hooks automatically stay disabled instead of risking a crash.

---

## 1. Verified Binary Surface

### A. Native Plugin Host (`PlugIn\PAINT\*.dll`)
- Loader routine: `0x142D1D1E0` (`PWExtensionModule::Load`).
- Export required: single C export `TriglavPluginCall` (verified against `PlugIn\PAINT\Sharp.dll`, which imports only `KERNEL32.dll`).
- **Important lifecycle finding:** `0x142D1D2C6..0x142D1D2E7` maintains an LRU cap (`[0x1451C44DC]`) on loaded plugin DLLs and unloads older modules via `0x142D1DAB0`.
- **Mitigation:** On attach/init, `CSP-Turbo` pins itself with `GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, ...)` so active hooks are never unloaded out from under CSP.

### B. 2D Tile Compositor (`Planeswalker::PWBlockRender`)
- Central dispatcher: `PWBlockRender::Render(PWBlockRender* this)` at **`0x143406890`** (called by 10 sites across `PWLayerRender`, e.g. `0x14250FC80`, `0x14250FF30`).
- Jump table at **`0x143406F90`** covers **38 blend modes (`0..37`)** across **46 distinct kernel functions** (`0x1433E8000..0x14340D000`, `41,703` instructions).
- **Measured bottleneck across all 46 kernels:** **`184` hardware integer divisions (`38 idiv` + `146 div`), `0` AVX/AVX2 (`ymm`) instructions.**
- **Concrete proven hot-loop bottlenecks:**
  - **Normal blend (`blend_mode = 0`, `0x143402B10`, RGB 100% opacity, no mask):** skips 8-byte transparent runs, then processes semi-transparent pixels **1 pixel at a time** with a hardware **`div eax, r9d`** per pixel (`t = (t * 255) / out_a`) and scalar byte-by-byte B/G/R blending.
  - **Multiply blend (`blend_mode = 2`, `0x1433FDEE0`, RGB no mask):** processes semi-transparent pixels **1 pixel at a time** with **THREE 64-bit signed `idiv rax, rbx` instructions per pixel** (`0x1433FE055`, `0x1433FE0A2`, `0x1433FE0ED`) dividing by `out_a * 65025` (where `out_a` is an 8-bit integer `1..255`).
  - **Add / Linear Dodge (`blend_mode = 11`, `0x1433F21FB`):** scalar pixel loop with **two 32-bit `div` instructions per pixel** (`0x1433F24B6`, `0x1433F2521`).

#### Verified `PWBlockRender` Layout (`sizeof == 0xC8`)
| Offset | Type | Field | Notes |
| --- | --- | --- | --- |
| `+0x00` | `void*` | `vtable` | `0x14463D928` |
| `+0x08` | `uint8_t*` | `src_rgb` | BGR(X) 4-byte or 1-byte planar color buffer |
| `+0x10` | `uint8_t*` | `src_alpha` | 1 byte/pixel alpha plane |
| `+0x18` | `uint8_t*` | `dst_rgb` | Destination BGR(X) buffer |
| `+0x20` | `uint8_t*` | `dst_alpha` | Destination 1 byte/pixel alpha plane |
| `+0x28` | `uint8_t*` | `mask` | Optional 1 byte/pixel layer mask (`NULL` if none) |
| `+0x30` | `int32_t` | `width` | Block width in pixels |
| `+0x34` | `int32_t` | `height` | Block height in pixels |
| `+0x38` | `int32_t` | `aligned8` | `1` when block X start & end are multiples of 8 |
| `+0x3C` | `int32_t` | `dst_mode` | `<= 1` standard 8-bit; `> 1` alternate path |
| `+0x44` | `int32_t` | `blend_mode` | Jump-table index `0..37` (`0`=Normal, `2`=Multiply, `11`=Add, …) |
| `+0x48` | `int32_t` | `opacity` | Fixed-point `0..256` (`0x100` = 100%) |
| `+0x4C` | `int32_t` | `composite_alpha` | `1` = update `dst_alpha`, `0` = preserve `dst_alpha` |
| `+0x50` | `int32_t` | `use_layer_color` | Nonzero when layer colorization is active |
| `+0x6C` | `int32_t` | `tone_mode` | `0` = normal raster, `2` = tone/monochrome threshold |
| `+0x84` | `int32_t` | `alpha_threshold_en` | Binary alpha threshold enable |
| `+0x94` | `uint32_t` | `src_format_flags` | Bit `0x20` = RGB color, bit `0x10` = grayscale |
| `+0x98` | `uint32_t` | `dst_format_flags` | `1` = alpha-only/mask; bit `0x10` = gray; `0x21` = RGB |
| `+0xA8` | `int32_t` | `src_rgb_stride` | Row stride in bytes |
| `+0xAC` | `int32_t` | `src_alpha_stride` | Row stride in bytes |
| `+0xB0` | `int32_t` | `dst_rgb_stride` | Row stride in bytes |
| `+0xB4` | `int32_t` | `dst_alpha_stride` | Row stride in bytes |
| `+0xB8` | `int32_t` | `mask_stride` | Row stride in bytes |
| `+0xBC` | `int32_t` | `src_bpp` | Bytes per source color pixel |

---

## 2. Three-Phase Build Plan

### Phase 1 — Offline-Verified AVX2 + LUT Compositor (`PWBlockRender` Accelerator)
1. **Build `cpp/csp_turbo/`** (MSVC C++20 `/arch:AVX2 /O2`).
2. **Implement bit-exact AVX2 + LUT kernels** for the highest-impact blend modes first:
   - **Normal (`mode 0`)**: 100% opacity (`0x143402B10`), `<100%` opacity (`0x143402290`), and masked (`0x143402510`).
     - Precompute 128 KiB L2-resident tables: `out_a[src_a][dst_a]` (`64 KiB`) and `blend_t_q15[src_a][dst_a]` (`128 KiB`), eliminating every `div` instruction.
     - Vectorize 8 pixels at a time with AVX2 (`_mm256_mullo_epi16` / `_mm256_add_epi32` / `_mm256_srli_epi32`), keeping transparent-run skip and opaque-run `memcpy`.
   - **Multiply (`mode 2`)**: (`0x1433FDEE0` + opacity/masked variants).
     - Replace **3× 64-bit `idiv` per pixel** (`divisor = out_a * 65025`) with exact precomputed 64-bit Barrett/magic reciprocal multipliers `[256]` + AVX2 SIMD.
   - **Fallback guarantee:** Every unhandled mode, layer-color flag, or tone mode delegates straight to the original CSP function — zero risk of visual corruption.
3. **Exhaustive offline parity & benchmark suite (`csp_turbo_tests.exe`):**
   - Test **all `256 × 256` `(src_a, dst_a)` combinations** across representative RGB values against a verbatim C++ reference of CSP's original formulas — require **0-ULP bit-exact match**.
   - Benchmark 4K (`3840 × 2160`) multi-layer tile compositing before vs. after on this CPU.
4. **Add lightweight profiling telemetry inside `PWBlockRender` hook** (disabled by default; toggled via config file `csp_turbo.ini` — no rebuild needed!) so once loaded, we see exact call counts and milliseconds per blend mode in real CSP sessions.

### Phase 2 — Timeline Playback & Responsiveness Acceleration
1. Run a **15-second live ETW (`wpr.exe`) trace** while reproducing slow animation playback and UI lag in CSP, plus read Phase 1's per-mode telemetry.
2. Target the measured top playback & UI bottlenecks:
   - **Playback pacing:** `timeBeginPeriod(1)` scoped strictly to active `PWTimeLinePlayer` playback (restored immediately on pause/stop).
   - **RAM/GPU playback frame cache:** Hook `PWTimeLinePlayerMode` (`0x142E53370`) / `PWCanvasView` presentation to cache composited playback frames in an uncompressed RAM ring buffer (or D3D11 staging texture) keyed by `(doc, frame, layer_dirty_counter)` so looped playback and scrubbing run at locked 24/30/60fps without re-compositing unchanged frames or hitting `PWZLibSwapCompressor`.
   - **UI responsiveness:** Inspect `PWLegacyUXWindowSurfaceImpl` (`0x1440BA5BA`) & `UXBitmapSurfaceSkia` dirty-rect frequency from the ETW trace; coalesce redundant full-panel CPU Skia repaints if confirmed hot.
   - **Multi-core tile dispatch:** If ETW shows `PWLayerRender` (`0x14250EBB0`) running single-threaded across tiles, parallelize independent `PWBlockRender` tile strips across a lightweight pinned worker pool (respecting CSP's own thread count).

### Phase 3 — Custom Feature Platform (Both Channels)
1. **Native `PlugIn\PAINT` Triglav SDK Template:** Clean C++20 wrapper for `TriglavPluginCall` (`Filter` / `Import` / `Export` modules) so new filters and format tools register natively inside CSP's menus.
2. **Custom UI / Timeline / Workflow Extension Layer:** Optional hotkey-toggled tool palette (using Direct2D/ImGui on a child/owned window only when the user opens it) hosting:
   - Live `CSP-Turbo` stats (compositor speedup, playback FPS, cache hit rate, quick enable/disable switches)
   - User-defined timeline/workflow features requested next.

---

## 3. Rollout & Safety Protocol
- All development, compilation, and bit-exactness verification happens **offline** inside `cpp/csp_turbo/`.
- No files in `C:\Program Files\CELSYS\...` are touched without explicit user go-ahead, and the running CSP process is never closed or interrupted.
- Live deployment is a single reversible DLL in `PlugIn\PAINT\` with an INI kill-switch (`enabled=0`) and automatic host-SHA-256 check.
