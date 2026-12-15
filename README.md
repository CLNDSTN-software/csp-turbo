# CSP-Turbo

Performance accelerator and workflow plugin for Clip Studio Paint `5.2.1.0` on Windows x64.

CSP-Turbo loads from Clip Studio Paint's plugin folder as a single reversible runtime DLL and never modifies `CLIPStudioPaint.exe` on disk. Before attaching any hook, it checks the host binary's SHA-256 hash against an embedded version map and falls back to stock Clip Studio Paint if the binary does not match.

[Install](#installation) | [Performance](#performance-metrics) | [Features](#features) | [Requirements](#system-requirements) | [Shortcuts & panels](#keyboard-shortcuts-and-panels) | [Build & docs](#documentation-and-building-from-source) | [Safety](#safety-and-privacy)

> [!WARNING]
> **Early public release:** CSP-Turbo has not been tested across all hardware, tablet drivers, or workflows, and experimental features may still have bugs. Keep regular backups of important `.clip` files, toggle Turbo off anytime with `Ctrl+Alt+Home`, and report issues using **Window -> CSP Turbo -> General -> Bug Reports & Logs -> Save log...**.

> [!NOTE]
> Built with AI, co-authored with Claude and Gemini. CSP-Turbo is an independent open-source project and is not affiliated with or endorsed by CELSYS, Inc.

## Installation

### 1-click GUI installer (recommended)

1. Download `CSP-Turbo-Setup.exe` from the Releases page, or build it locally with `build.ps1 -ReleaseSingleDll -BuildInstaller`.
2. Run `CSP-Turbo-Setup.exe`. It detects your Clip Studio Paint folder, verifies binary compatibility and the embedded `CSP-Turbo.dll` SHA-256 hash, unblocks the DLL, and adds an entry in Windows **Installed Apps** for 1-click updates or removal.
3. Click **Install CSP-Turbo**, then click **Launch Clip Studio Paint**. Press `Ctrl+Alt+T` or open **Window -> CSP Turbo** to configure settings.

CSP-Turbo stores settings, backups, actions, and logs in `%LOCALAPPDATA%\CSP-Turbo\`.

<details>
<summary><strong>Manual DLL installation</strong> (<code>CSP-Turbo-v1.0.3-Win64-CSP5.2.1.zip</code>)</summary>

1. Download `CSP-Turbo-v1.0.3-Win64-CSP5.2.1.zip` from the Releases page and extract `CSP-Turbo.dll`.
2. Right-click `CSP-Turbo.dll`, open **Properties**, and check **Unblock** if Windows shows a security notice at the bottom of the dialog.
3. Copy `CSP-Turbo.dll` into Clip Studio Paint's plugin folder:

```text
C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\PlugIn\PAINT\CSP-Turbo.dll
```

4. Launch Clip Studio Paint. Press `Ctrl+Alt+T` or open **Window -> CSP Turbo** to configure settings.

</details>

<details>
<summary><strong>Disable or uninstall</strong></summary>

- **Toggle off live:** Press `Ctrl+Alt+Home` or turn **Turbo on** off in **Window -> CSP Turbo**. All custom UI elements and state revert to stock Clip Studio Paint.
- **Disable before launch:** Create an empty file named `DISABLED` in `%LOCALAPPDATA%\CSP-Turbo\` or next to `CSP-Turbo.dll`.
- **Uninstall:** Run `CSP-Turbo-Setup.exe` or open Windows **Settings -> Installed Apps -> CSP-Turbo** and click **Uninstall**. To remove manually, close Clip Studio Paint and delete `CSP-Turbo.dll` from `PlugIn\PAINT\`.

</details>

## Performance metrics

Headline speedups measured on Clip Studio Paint `5.2.1.0` (Windows x64) and `csp_turbo_tests.exe`. Open any section below for full tables and methodology.

| Workload | Baseline | CSP-Turbo `v1.0.3` | Result |
| --- | --- | --- | --- |
| Live GPU playback with 3D layers (2048x1536 LOD 0, ~160 layers, 2 animated 3D) | ~15 to 20 fps, 33 to 50 ms CPU | **24.01 fps locked**, **1.40 ms** CPU median | **417.3 fps** uncapped, 0 full 3D re-renders |
| Live GPU playback on 8K 2D stack (7680x4320, 500 layers, 240 frames) | ~29.6 s pre-render freeze | **~3 to 5 ms** start, **55 to 58 fps** live | Instant playback without CPU pre-render |
| 4K keyframed pre-render (97 frames, 145 layers, cold) | 41.27 s to 41.81 s | **3.50 s** CPU / **1.59 s to 1.73 s** GPU | **11.8x** CPU, **24.2x to 26.4x** GPU |
| 4K layer compositing and blending (10 layers, 6 threads) | 69.0 ms to 581.8 ms | **2.2 ms to 40.1 ms** | **8.9x to 31.9x** faster (0-ULP bit-exact) |
| 4K zoomed-out viewport downsample (10 layers, 6 threads) | 103.0 ms to 202.4 ms | **4.6 ms to 9.0 ms** | **11.4x to 43.9x** faster |
| Swap I/O and auto-recovery saves | Up to 80 syscalls/slab, multi-second stalls | **1 syscall/slab**, **<= 2 ms** UI backup slice | Up to **80x** fewer swap syscalls |

<details>
<summary><strong>Live GPU Animation Playback and GPU Timeline</strong>: 24.01 fps locked, 1.40 ms CPU median (417.3 fps uncapped)</summary>

Measured live inside Clip Studio Paint `5.2.1.0` on a heavy multi-layer animation with 3D layers (`2048x1536` LOD 0, 149 to 163 visible layers out of 340 to 370 total, 2 animated/panning 3D layers, sub-pixel keyframed folders):

| Live GPU playback pass | Emit FPS | Uncapped FPS | Median CPU time | Upload median | Full 3D re-renders | D3D11 GPU time |
| --- | --- | --- | --- | --- | --- | --- |
| Before `v1.0.3` CPU-bottleneck pass (512 MB cap) | ~15 to 20 fps | ~25 to 35 fps | ~33 to 50 ms (232.8 ms spike) | 12.25 ms (~289 tiles/f) | 144 calls | unmeasured |
| `v1.0.3` Cold Pass 1 (3 GB GPU-sized auto budget) | 22.84 fps | 78.5 fps | **6.68 ms** | **0.10 ms** (GPU staged) | **0 calls** | 4.08 ms avg |
| `v1.0.3` Warm Pass 2+ (resident 2D + canonical 3D) | **24.01 fps** | **417.3 fps** | **1.40 ms** (1.77 ms p90) | **0.05 ms** (~3 tiles/f) | **0 calls** | 4.22 ms avg |

- **Zero thrashing:** 0 memo exhaustions and 1 strip across 233,000+ resamples, 0 disk swaps during Pass 2, and live pixel parity verified on `1872x1322`.
- **8K 2D stack (`7680x4320`, 500 layers, 240 frames / 10 s at 24 fps, cold 0 MB VRAM):** Starts playback in ~3 to 5 ms (~113 to 123 ms cold time-to-first-frame vs ~29.6 s stock CPU pre-render freeze) and sustains 55 to 58 fps live (268 to 290 fps headless GPU benchmark), including 100% zoom (`lod=0`) and 2D-keyframed affine layers.
- **GPU Timeline and frame-limiter pacing:** Composites Timeline playback and scrubbing on an independent DirectComposition layer (bypassing over 600 megapixels of GDI Timeline repaints across two 10-second loops) and aligns delayed Timeline refreshes into inter-frame gaps under external 60 Hz frame limiters, cutting starved Timeline presents from `98.2%` (`56/57`) down to `5.1%` (`8/157`) on warm 24 fps loops.

</details>

<details>
<summary><strong>4K keyframed animation pre-render and caching</strong>: 11.8x CPU AVX2, 24.2x to 26.4x GPU compute</summary>

Measured on a 97-frame, 145-layer 4K keyframed animation cold pre-render (`clear_precache=1`), verified byte-for-byte identical across sampled pre-cached frames:

| Cold playback pre-render mode (97 frames, 4K keyframed stack) | Median time | Speedup vs stock |
| --- | --- | --- |
| Stock Clip Studio Paint | 41.27 s to 41.81 s | 1.0x |
| CSP-Turbo CPU AVX2 (multi-core zero-copy bicubic) | 3.50 s | 11.8x |
| CSP-Turbo GPU compute (true cold, empty VRAM) | 1.73 s | 24.2x |
| CSP-Turbo GPU compute (persistent VRAM cache) | 1.59 s | 26.4x |

- **Per-tile LZ4 composite cache:** Caches composited 256x256 tiles in RAM (up to 2 GB default, trimmed automatically under memory pressure) so looped playback, scrubbing, and localized edits re-render only modified tiles.
- **Playback pacing:** VSync-aligned presentation and 1 ms timer resolution active during playback reduce frame-pacing jitter and tearing.
- **3D layers (experimental):** Combines pose-keyed and canonical-space GPU VRAM caching, OpenGL state shadowing, batched macro-tile FBO rendering, AVX2 readback un-premultiply, and a 3D RAM tile cache to eliminate redundant 3D OpenGL renders during looped playback and scrubbing.

</details>

<details>
<summary><strong>Layer compositing and blending (4K, 10 layers)</strong>: 8.9x to 31.9x faster on 6 threads</summary>

Replaces Clip Studio Paint's scalar integer-division loops with bit-exact AVX2 SIMD kernels and precomputed L2 lookup tables, dispatched in parallel strips across CPU cores. Plain unmasked full-opacity copies stay at `1.0x` because they are memory-bandwidth bound.

| Compositing workload (10 layers, 3840x2160) | Stock scalar ref | AVX2 1 thread | AVX2 6 threads | 6-thread speedup |
| --- | --- | --- | --- | --- |
| Normal 100% (opaque canvas) | 103.3 ms | 16.4 ms (6.3x) | 7.4 ms | 13.9x |
| Normal masked 70% | 202.5 ms | 29.7 ms (6.8x) | 9.1 ms | 22.3x |
| Multiply 70% | 332.6 ms | 51.5 ms (6.5x) | 20.9 ms | 15.9x |
| Screen 70% | 412.2 ms | 34.0 ms (12.1x) | 12.9 ms | 31.9x |
| LightTable RGB Layer Color 50% | 581.8 ms | 102.6 ms (5.7x) | 25.8 ms | 22.6x |
| LightTable Grayscale Cel 50% | 281.0 ms | 36.8 ms (7.6x) | 14.3 ms | 19.7x |
| Normal Alpha-Only (mask) | 69.0 ms | 4.5 ms (15.4x) | 2.2 ms | 31.1x |
| Copy Mode30 Masked 70% | 356.7 ms | 191.0 ms (1.9x) | 40.1 ms | 8.9x |
| Copy Mode30 Full 100% | 12.1 ms | 13.9 ms (0.9x) | 12.5 ms | 1.0x (memory-bound) |

</details>

<details>
<summary><strong>Zoomed-out viewport downsampling (4K, 10 layers)</strong>: 11.4x to 43.9x faster on 6 threads</summary>

Multi-core AVX2 viewport clear, fill, copy, nearest/bilinear/area-box resampling, sparse-tile skipping, and batched screen blits cut per-frame CPU overhead while panning, zooming, and rotating.

| Viewport downsample workload (10 layers, 3840x2160) | Stock scalar ref | AVX2 1 thread | AVX2 6 threads | 6-thread speedup |
| --- | --- | --- | --- | --- |
| Zoom-out 50% (2x2) Normal | 202.4 ms | 15.0 ms (13.5x) | 4.6 ms | 43.9x |
| Zoom-out 25% (4x4) Normal | 103.0 ms | 26.7 ms (3.9x) | 9.0 ms | 11.4x |

</details>

<details>
<summary><strong>Disk swap I/O, invisible backups, UI responsiveness, and benchmark methodology</strong></summary>

- **Contiguous swap I/O coalescing (`SWP_0`):** Merges contiguous 16 KB tile slots inside each 1.25 MB swap slab into a single `ReadFile` or `WriteFile` call under Clip Studio Paint's global swap lock, collapsing up to 80 syscalls into 1.
- **Memory-pressure protection:** Samples Clip Studio Paint's `MemCheck` ceiling every 200 ms and trims CSP-Turbo caches first so Clip Studio Paint avoids swap-file thrashing.
- **Faster `.clip` loading and saving:** Uses zero-alloc RFC 1951 inflate, AVX2 Adler-32 checksums, sequential read hints, SQLite page caching and WAL tuning, and faster undo and swap compression.
- **Invisible 1-second backups:** Replaces Clip Studio Paint's blocking 15-minute auto-recovery save with `<= 2 ms` UI-thread tile capture ~1 second after pen lift plus low-priority background SQLite WAL writes.
- **UI responsiveness:** Coalesces burst `InvalidateRect` storms, tooltip floods, and Tool Property rebuilds; caches GDI text rendering and measurement, monitor DPI queries, `RTDynamicCast` lookups, and SQLite preference and schema checks; and isolates Timeline drawing from canvas dirty flags.
- **CPU kernel methodology:** Kernel table timings come from `.\cpp\csp_turbo\build\csp_turbo_tests.exe` on an 8-core, 16-thread Windows x64 CPU (6 worker threads), compiled with MSVC `/O2` (`kernels_ref.obj` vs `/O2 /arch:AVX2` `kernels_avx2.obj`). Every blend kernel passes 0-ULP bit-exact verification across all 65,536 `(src_alpha, dst_alpha)` pairs before timing (~82.9 million pixel blends per case). Run `csp_turbo_tests.exe` locally after building to measure your own CPU.
- **Live GPU methodology:** Live GPU playback and pre-render metrics come from running Clip Studio Paint `5.2.1.0` sessions on Windows x64 with a 12 GB Direct3D 11 desktop GPU, using in-process frame telemetry, non-blocking D3D11 hardware GPU timestamp queries, and live GPU-vs-CPU pixel-parity checks. Real-world frame times vary by canvas resolution, layer and 3D scene complexity, GPU VRAM, and system RAM headroom.

</details>

## Features

All settings live in **Window -> CSP Turbo** (`Ctrl+Alt+T`). Open any category below to inspect every feature.

<details open>
<summary><strong>Performance</strong> (GPU Animation Playback, GPU Timeline, AVX2 compositing, 3D acceleration, fast I/O)</summary>

- **Full GPU Animation Playback and interactive GPU canvas (experimental):** Bypasses Clip Studio Paint's blocking CPU playback pre-render and composites eligible animations plus pan, zoom, rotate, and scrub frames directly on Direct3D 11. Supports all 30 integer blend modes, depth-64 folders, masks, clip-to-below groups, 8-bit and 1-bit monochrome layers, Layer Color and Expression Color, 1D/luma tonal corrections, 3D tetrahedral LUTs and Color Profile Proofing, ProxyFx leaf effects (Border, Watercolor, Tone, Extract Line), Gradient and Image Material layers, 3D/Vector/Text lazy materialization with materialize-ahead, pose-keyed 3D VRAM caching and canonical-space 3D pan caching, and affine plus projective/perspective keyframe transforms. Uses an exact separable GPU area-box viewport filter and pixel-aligned overlay guides, with automatic fallback to stock rendering for unsupported layer types.
- **GPU Timeline (experimental):** Composites the Timeline on the shared Direct3D 11 and DirectComposition host during scrubbing, playback, horizontal and vertical panning, continuous zoom, and Temp Loop handle dragging, with automatic pixel-parity checking and external frame-limiter present coordination.
- **Render details beside FPS (experimental):** Shows a crisp, theme-aware readout next to Clip Studio Paint's playback FPS counter displaying active VRAM usage, LOD, tile count, render mode (GPU vs CPU), per-frame render time, and FPS across both GPU and settled CPU frames.
- **Multi-core AVX2 compositing and viewport rendering:** Accelerates layer compositing, viewport pan, zoom, rotate, mipmaps, rotated 2x2 and 3x3 area-box downscaling, and color math across CPU cores.
- **CPU + GPU keyframed animation resampling:** Bit-exact multi-core zero-copy AVX2 bicubic resampling (`11.8x` faster on CPU) plus optional persistent-VRAM Direct3D 11 GPU compute offload (`24x` to `26x` faster cold pre-renders with byte-for-byte parity).
- **Smooth zoom, orbital rotation, and wider double-tap reset:** Optional monitor-matched smooth zoom and rotate, orbital canvas rotation around drag start, and **Wider double-tap to reset rotation (experimental)** with configurable tap radius (`36 px` default, `8` to `120 px`) while rotating with `R` or `Shift+Space`.
- **Tile, frame, and 3D layer caching:** Reuses untouched 256x256 composite tiles in RAM, adds OpenGL state shadowing, batched macro-tile FBOs, AVX2 readback un-premultiply, and a 3D RAM tile cache.
- **Brush, input, and file responsiveness:** Removes active-stroke bottlenecks, recovers stale Wintab pen proximity locks, speeds up `.clip` load/save and SQLite access, and cuts copy, paste, undo, and palette-drag freezes.

</details>

<details>
<summary><strong>Drawing and fill</strong> (Smart Fill, Shift-Line Pressure & angle snap, Brush Size Lock, Redo Recovery, Layer Preview, Dim Eye)</summary>

- **Smart Fill:** Anti-aliased sub-pixel flood fill inside Clip Studio Paint's Fill tool with configurable gap detection (32 to 512 px), soft and textured brush pore rescue, multi-pocket drag-to-fill, an optional **Gap Fill Suggestions** toggle, and multi-hop downstream gap detection. Click or drag across leak rings to close gaps along exact centerlines, `Shift+drag` to draw a custom dam, `Shift+click` to flip the kept side, `Ctrl+drag` to let color through a pinch, or `Ctrl+Shift+click` to quick-unfill.
- **Shift-Line Pressure:** Holding `Shift` to draw straight lines captures peak stylus pressure through pen release and interpolates width along the line, with configurable pressure bounds and optional modifier-held angle snapping (`Shift+Ctrl` by default, or `Shift+Alt`, 1° to 90° steps).
- **Per-tool Brush Size Lock:** Places a native padlock beside the Brush Size slider in **Tool Property** (including brushes with expandable Brush Size rows) plus an optional toggle hotkey.
- **Undo Tree and Redo Recovery:** Archives overwritten redo branches when you undo and draw something new so you can restore earlier branches by hotkey or browse them in **Window -> Redo Recovery**.
- **Layer Preview popup:** Briefly shows the active layer's name, folder path, type, blend mode, opacity, and thumbnail when the Layer palette is closed, collapsed, tabbed away, or hidden with `Tab`.
- **Dim Eye on Empty Layers (experimental):** Draws the Layer palette eye icon dimmed for empty raster layers and folders containing only empty layers using Clip Studio Paint's native dimmed-eye look, updating immediately after strokes and erasures.

</details>

<details>
<summary><strong>Workspace and navigation</strong> (Command Bar Groups, Side-by-Side Panel Docking, Double-Tap Header Collapse)</summary>

- **Command Bar Groups:** Save and switch between multiple Command Bar presets from a native pill dropdown or hotkey while keeping your stock default Command Bar protected and restored in Stock Mode.
- **Side-by-side panel docking:** Drag a docked palette onto the left or right edge of another docked palette to dock them side by side with a draggable vertical resize divider, including recursive nested splits and bottom-panel vertical splits. Honors Clip Studio Paint's **Fix width/height of palette dock** and survives workspace loads and Stock Mode toggles cleanly.
- **Double-Tap Header Bar to Collapse Dock (experimental):** Double-tap the header bar of a left, right, or bottom palette dock (or its collapsed side strip) with mouse, Wintab stylus, or Windows Ink to collapse or expand it using Clip Studio Paint's native chevron actions, without affecting dock dragging or floating panels.

</details>

<details>
<summary><strong>Animation and timeline</strong> (Temp Loop Points, Remember Timeline View, Canvas Scrubbing, Selection Sync)</summary>

- **Temporary Timeline Loop Points:** Draggable non-destructive In and Out handles on the Timeline ruler with frame or cel snapping, scoped independently per document and timeline across file tabs.
- **Remember timeline view between tabs (experimental):** Saves and restores each file tab's timeline horizontal/vertical scroll and zoom level automatically when switching open documents.
- **Canvas playback scrubbing and clicks:** Drag horizontally on the canvas during playback to scrub frames or cels, and configure left-click or right-click playback actions.
- **Timeline modifiers and selection sync:** Adds `Ctrl` and `Alt` folder expand modifiers matching the Layer palette, plus automatic Timeline-to-Layer multi-cel selection sync.

</details>

<details>
<summary><strong>Automation and crash protection</strong> (Actions+, Bug Reports & Logs, Time-Travel Backup & Recovery)</summary>

- **Actions+:** Visual block editor and two-way text scripting engine with live step recording, `if` / `elif` / `else` conditions, compound boolean combiners, loops, tiered layer search, layer-based auto tool switching, key-state lifecycle triggers (tap, hold, long hold, release, double-tap), and native **File -> Shortcut Settings...** integration. See [Actions+ script reference](docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md).
- **Bug Reports & Logs (experimental):** One click saves a privacy-redacted plain `.txt` log ready to attach to a [GitHub bug report](https://github.com/CLNDSTN-software/csp-turbo/issues/new/choose). Open **Window -> CSP Turbo -> General -> Bug Reports & Logs**, pick a time frame (**Last 1 minute**, **Last 5 minutes**, **Last 15 minutes**, **Last 1 hour**, or **Entire session**), and click **Save log...**. The log freezes the click timestamp, includes CSP-Turbo and Clip Studio Paint versions, settings, performance timeline, freeze spikes, and recent events, and strips usernames, local paths, and artwork file names automatically. **Open folder** reveals the saved file. Everything stays in memory until you click Save.
- **Time-Travel Backup and Recovery:** Captures micro-budgeted (`<= 2 ms`) tile snapshots and newly created layer journals as soon as 1 second after pen lift and compacts checkpoints on a low-priority background thread. Browse snapshots with two-tier full-canvas previews in **Window -> Time-Travel History**, protect `Ctrl+S` saves with atomic writes, recover non-destructively into a separate `.clip` copy, and optionally disable Clip Studio Paint's 15-minute auto-recovery freeze.

</details>

## System requirements

CSP-Turbo trades extra RAM, burst multi-core CPU, and optional disk or VRAM space for lower latency. If you update Clip Studio Paint to a newer build without a verified symbol map yet, CSP-Turbo drops into safe stock passthrough mode so Clip Studio Paint opens normally.

| Resource | Minimum | Recommended |
| --- | --- | --- |
| OS | Windows 10 or Windows 11 (64-bit) | Windows 10 or Windows 11 (64-bit) |
| Host app | Clip Studio Paint `5.2.1.0` (Windows x64) | Clip Studio Paint `5.2.1.0` (Windows x64) |
| CPU | x64 CPU with **AVX2** (Intel 4th-gen Core / AMD Ryzen or newer), 4 physical cores | 6 to 8+ physical cores with AVX2 |
| RAM | 8 GB (lower cache limits in `csp_turbo.ini` on large files) | 16 GB for illustration; 32 GB+ for long 4K animations or 3D-heavy canvases |
| Storage | 50 MB for plugin and logs | SSD with 2 GB+ free for Time-Travel History (`%LOCALAPPDATA%\CSP-Turbo\`) |
| GPU (optional) | Any GPU supported by Clip Studio Paint | Direct3D 11 GPU with 4 GB+ VRAM (8 to 12 GB+ for multi-layer 3D GPU playback) |

<details>
<summary><strong>How CSP-Turbo uses RAM, CPU, disk, and GPU VRAM</strong></summary>

- **RAM (caches and pools):** Default caps are `composite_cache_mb=2048` (LZ4-compressed per-tile composite cache), `tile_slab_pool_mb=384` (virtual-memory tile pool drained after 60 s idle), up to 512 MB for the 3D RAM tile cache (allocated only when 3D layers render and trimmed under memory pressure), and `sqlite_cache_kb=65536` (right-sized for small databases). Every 200 ms, CSP-Turbo monitors Clip Studio Paint's live `MemCheck` ceiling, keeps up to 768 MB reserved for Clip Studio Paint's tile slabs, and trims or pauses its caches before pushing Clip Studio Paint into swap thrashing.
- **CPU (short multi-core bursts):** Dispatches compositing and viewport passes across physical cores (`parallel_for_threads`), initializes secondary pools lazily, and limits Windows' 1 ms timer resolution to active interaction or playback so idle Clip Studio Paint stays quiet.
- **Disk (Time-Travel History):** Writes deduplicated tile journals and rolling checkpoints on a low-priority background thread under `%LOCALAPPDATA%\CSP-Turbo\history\` up to `history_budget_mb=2048` (2 GB default, pruned after 14 days or when full).
- **GPU VRAM (optional experimental features):** **Full GPU Animation Playback** streams visible 256x256 tiles into a sparse Direct3D 11 `Texture2DArray` page pool (`gpu_playback_vram_mb=0` auto-sizes from available dedicated GPU VRAM and free system RAM up to 3 GB on 12 GB+ GPUs while tapering cleanly under low free system RAM, exempting dedicated GPU VRAM from Clip Studio Paint's private-memory check so GPU caches do not trigger disk swaps; plus 32 MB mapped upload staging textures and `gpu_playback_lut_vram_mb=32` for LUTs; reclaimed after 45 s idle, 20 s under mild memory pressure, or 5 s under critical pressure, and freed immediately in Stock Mode). **GPU Timeline** uses up to `gpu_timeline_vram_mb=64` (reclaimed after 45 s idle). **GPU keyframe transforms** uses up to `gpu_resample_vram_mb=512` (capped to 25% of dedicated VRAM, reclaimed after 60 s idle or 5 s under pressure). 3D macro-tile FBO batching allocates larger OpenGL targets (up to `macro_tile_3d_max_dim=4096`) only while rendering 3D layers.

</details>

<details>
<summary><strong>Tuning for 8 GB RAM or battery-powered laptops</strong></summary>

Edit `%LOCALAPPDATA%\CSP-Turbo\csp_turbo.ini` (reloads live without restarting):

- Lower `composite_cache_mb` to `256` or `512` and `tile_slab_pool_mb` to `128`.
- Lower `parallel_for_threads` to `4` (or half your physical cores) to reduce fan noise and battery draw.
- Disable **Time-Travel Backup**, **GPU keyframe transforms**, or **3D layer acceleration** in **Window -> CSP Turbo** for zero background disk writes or extra GPU memory usage.

</details>

## Keyboard shortcuts and panels

All shortcuts apply only while Clip Studio Paint has focus and can be changed in **Window -> CSP Turbo** or `csp_turbo.ini`. Every custom window registers as a native dockable Clip Studio Paint palette in the **Window** menu and follows live Dark and Light themes.

<details>
<summary><strong>Default keyboard shortcuts and native panels</strong></summary>

| Shortcut | Action |
| --- | --- |
| `Ctrl+Alt+T` | Open or toggle **Window -> CSP Turbo** |
| `Ctrl+Alt+Home` | Toggle CSP-Turbo on or off live |
| `Ctrl+Alt+Insert` | Force a canvas render refresh |
| `Ctrl+Shift+X` | Restore the latest archived Redo Recovery branch |
| `Ctrl+Alt+L` | Toggle Temporary Timeline Loop Points |
| `Ctrl+Alt+G` | Cycle to the next Command Bar group |
| `Ctrl+Alt+End` | Save a 30-second hotspot diagnostic capture (developer builds only) |

**Native panels:**
- **Window -> CSP Turbo** (**Tools**, **Performance**, and **General** tabs with folding sections and a pinned **Turbo on** and **Refresh canvas** bar)
- **Window -> Redo Recovery**
- **Window -> Time-Travel History**
- **Window -> Actions+ Studio**
- **Window -> My Actions+**

</details>

## Documentation and building from source

<details>
<summary><strong>Documentation and repository layout</strong></summary>

| Document | Contents |
| --- | --- |
| [docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md](docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md) | Actions+ scripting language, all 33 blocks, 70+ live state keys, triggers, operators, functions, validator rules, and recipes. |
| [docs/CSP_VERSION_MIGRATION_PLAYBOOK.md](docs/CSP_VERSION_MIGRATION_PLAYBOOK.md) | Symbol-map architecture, struct offset verification, and checklist for new Clip Studio Paint versions. |
| [docs/running_file_history_design.md](docs/running_file_history_design.md) | WAL tile journal and `.clip` splicer behind Time-Travel History. |
| [CHANGELOG.md](CHANGELOG.md) | Release history and changes. |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Build instructions, automated guardrails, test suite, and pull request checklist. |
| [SECURITY.md](SECURITY.md) | Security guarantees, privacy boundaries, and vulnerability reporting. |

| Path | Purpose |
| --- | --- |
| `cpp/csp_turbo/` | C++20 plugin source, loader shim, unit and parity tests (`csp_turbo_tests.exe`), and `build.ps1`. |
| `profiles/` | SHA-256-pinned symbol and struct-offset maps (`csp_<sha8>.map`) and migration reference snapshots. |
| `docs/` | Actions+ script reference and engineering docs. |
| `specs/` | Technical design specifications. |
| `scripts/` | Build verifier (`verify_csp_turbo_dll.py`), symbol map generator (`build_csp_symbol_map.py`), migration helpers, and history recovery CLI. |
| `VERSION` | Base version string stamped into dev (`X.Y.Z_dev_N`) and release (`X.Y.Z`) builds. |
| `csp_turbo.ini` | Default live-reloading configuration template. |

</details>

<details>
<summary><strong>Build from source</strong> (Visual Studio 2022+ x64, <code>pwsh</code>, Python 3)</summary>

**Standalone single-file release build and 1-click installer:**

Produces a self-contained `bin\CSP-Turbo.dll` with the verified symbol map embedded, OS-only DLL imports, and no hot-reload shim or developer tab, plus `bin\CSP-Turbo-Setup.exe` (LZMS-compressed payload).

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1 -ReleaseSingleDll -BuildInstaller
.\bin\CSP-Turbo-Setup.exe --self-test | Out-Host
.\cpp\csp_turbo\build\csp_turbo_tests.exe
py -3 .\scripts\verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check
```

**Developer hot-reload build:**

Produces `bin\CSP-Turbo-Core.dll`, the loader shim `cpp\csp_turbo\build\CSP-Turbo.dll`, and unit tests stamped with `{VERSION}_dev_{build}`.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1
.\cpp\csp_turbo\build\csp_turbo_tests.exe
py -3 .\scripts\verify_csp_turbo_dll.py
```

</details>

## Known issues and caveats

<details>
<summary><strong>View known issues, experimental toggles, and bug-reporting steps</strong></summary>

- **Experimental toggles:** Settings tagged **experimental** in **Window -> CSP Turbo** are enabled by default so issues surface early. Turn off any individual toggle or press `Ctrl+Alt+Home` to return to stock Clip Studio Paint immediately.
- **Clip Studio Paint version lock:** Targets Clip Studio Paint `5.2.1.0` (Windows x64) only. Newer builds start in safe stock passthrough until a verified symbol map is added.
- **Smart Fill edge cases:** Stock Fill options such as vector-path boundaries and stop-color lists fall back to stock Fill. Very soft or textured brushes, hairline gaps, and tight acute corners may occasionally show slight overfill or edge mismatch.
- **Time-Travel Backup timing:** Raster pixel strokes capture ~1 second after pen lift, while structural edits capture at the next idle checkpoint (10 s default) or manual save. Use Time-Travel History alongside normal `Ctrl+S` saves, not as a replacement.
- **Workspace UI customization:** Side-by-side panel docking and Command Bar Groups modify live Clip Studio Paint layouts. Unusual multi-monitor DPI setups or heavily customized workspaces may hit layout quirks; `Ctrl+Alt+Home` reverts to stock state.
- **Dim Eye on Empty Layers:** Vector, text, 3D, paper, fill, gradient, tone, and correction layers always keep a full-strength eye. The eye updates after each finished stroke or edit rather than mid-stroke.
- **GPU Playback and GPU Timeline:** Unsupported effects or B-spline mesh warps fall back automatically to stock CPU rendering, and turning off **GPU playback renderer** or **GPU Timeline** restores stock CPU rendering immediately.
- **Shift-Line angle snap shortcut:** **Angle snap while holding modifier** (`Shift+Ctrl`) overrides Clip Studio Paint's default `Shift+Ctrl` Select Layer shortcut on brush tools. Switch the modifier to `Alt` or turn off angle snapping under **Tools -> Shift-Line Pressure** to keep stock `Shift+Ctrl`.
- **3D layer GPU variance:** Experimental 3D OpenGL optimizations may behave differently across GPU vendors and drivers. Disable 3D acceleration under **Performance** if 3D objects render incorrectly.
- **Reporting bugs:** Open an issue with the **Bug report** template on GitHub including your CSP-Turbo version, Clip Studio Paint version, steps to reproduce, whether `Ctrl+Alt+Home` resolves it, and a privacy-redacted log saved from **Window -> CSP Turbo -> General -> Bug Reports & Logs -> Save log...**.

</details>

## Safety and privacy

- **Offline only:** CSP-Turbo makes zero network connections and collects zero telemetry.
- **Bug report logs stay on your PC:** The **Bug Reports & Logs** recorder lives only in memory. A `.txt` file is written only when you click **Save log...**, only where you choose, and with usernames, local paths, and artwork file names redacted automatically.
- **OS-only imports and strict W^X:** Release builds link only standard Windows system DLLs, strip developer profiler and subprocess APIs, embed `VS_VERSION_INFO` metadata with a valid PE checksum, and lock hook trampolines to `PAGE_EXECUTE_READ`.
- **Non-destructive with crash-loop protection:** `CLIPStudioPaint.exe` is never modified on disk, Time-Travel recovery always writes to a new `.clip` copy, and a crash within 15 seconds of launch causes the next startup to skip hooks automatically.

<details>
<summary><strong>Windows Defender and antivirus false positives</strong></summary>

Because CSP-Turbo is an unsigned native C++ plugin that hooks Clip Studio Paint functions in memory (`VirtualProtect`) and listens for optional tool hotkeys (`GetAsyncKeyState`), Windows Defender SmartScreen or cloud ML heuristics may occasionally flag a newly released unsigned binary. Every release publishes exact SHA-256 checksums, all source code is public under MIT, and you can build the identical standalone `CSP-Turbo.dll` locally with `build.ps1 -ReleaseSingleDll`.

</details>

## License

MIT License. See [LICENSE](LICENSE).
