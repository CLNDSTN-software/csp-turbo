# CSP-Turbo

Performance accelerator and workflow plugin for Clip Studio Paint on Windows x64.

CSP-Turbo loads from Clip Studio Paint's plugin folder as a single reversible runtime DLL. It never modifies `CLIPStudioPaint.exe` on disk. Before attaching any hook, it checks the host binary's SHA-256 hash against an embedded version map and falls back to stock Clip Studio Paint if the binary does not match.

> **Early public release:** CSP-Turbo has not been fully tested across all hardware, tablet drivers, or workflows and may be unstable. Some features (especially those marked **experimental** in **Window -> CSP Turbo**) may be buggy or behave unexpectedly. Keep regular backups of important `.clip` files, toggle Turbo off anytime with `Ctrl+Alt+Home`, and please file bug reports on the **Issues** tab.
>
> Built with AI, co-authored with Claude and Gemini. CSP-Turbo is an independent open-source project and is not affiliated with or endorsed by CELSYS, Inc.

## System requirements and resource usage

CSP-Turbo trades extra RAM, burst multi-core CPU, and optional disk space for lower latency. On default settings it uses more system resources than stock Clip Studio Paint.

| Resource | Minimum | Recommended |
| --- | --- | --- |
| OS | Windows 10 or Windows 11 (64-bit) | Windows 10 or Windows 11 (64-bit) |
| Host app | Clip Studio Paint `5.2.1.0` (Windows x64) | Clip Studio Paint `5.2.1.0` (Windows x64) |
| CPU | x64 CPU with **AVX2** support (Intel 4th-gen Core / 2013 or newer, AMD Excavator / Ryzen or newer), 4 physical cores | 6 to 8+ physical cores with AVX2 |
| RAM | 8 GB (lower cache limits in `csp_turbo.ini` on large files) | 16 GB for illustration; 32 GB+ for long 4K animations or 3D-heavy canvases |
| Storage | 50 MB for plugin and logs | SSD with 2 GB+ free for Time-Travel History (`%LOCALAPPDATA%\CSP-Turbo\`) |
| GPU (optional) | Any GPU supported by Clip Studio Paint | Direct3D 11 GPU with 4 GB+ VRAM for experimental full GPU animation playback, GPU keyframe transforms, and 3D layer acceleration |

If you update Clip Studio Paint to a newer version that does not have a verified symbol map yet, CSP-Turbo starts in safe stock passthrough mode so Clip Studio Paint opens normally.

### How CSP-Turbo uses more resources than stock Clip Studio Paint

- **RAM (caches and buffer pools):** CSP-Turbo keeps optional caches in memory to avoid recomputing tiles and triggering OS page faults. Default caps are `composite_cache_mb=2048` (up to 2 GB LZ4-compressed per-tile composite cache), `tile_slab_pool_mb=384` (up to 384 MB virtual-memory tile buffer pool, automatically drained back to Windows after 60 seconds idle), up to 512 MB for the 3D layer tile cache (allocated only when 3D layers are rendered and trimmed under memory pressure), and `sqlite_cache_kb=65536` (automatically right-sized for small app/config databases so only large databases and `.clip` working files use the full 64 MB cache and 512 MB mmap ceiling). Every 200 ms, CSP-Turbo monitors Clip Studio Paint's live `MemCheck` ceiling, keeps up to 768 MB reserved for Clip Studio Paint's own tile slabs, and trims or pauses its caches automatically before pushing Clip Studio Paint into disk swap thrashing.
- **CPU (short multi-core bursts):** Stock Clip Studio Paint leaves several compositing and viewport passes single-threaded. CSP-Turbo dispatches work across physical-core worker threads (`parallel_for_threads` capped to physical cores), initializes secondary CPU pools lazily on first use, and gates Windows' 1 ms timer resolution to active interaction or playback so idle Clip Studio Paint stays quiet on CPU and battery.
- **Disk (Time-Travel History):** With Time-Travel Backup enabled, a low-priority background thread writes deduplicated tile journals and rolling checkpoints under `%LOCALAPPDATA%\CSP-Turbo\history\` up to `history_budget_mb=2048` (2 GB default, pruned after 14 days or when full).
- **GPU VRAM (optional experimental features):** **Full GPU Animation Playback** streams only visible 256x256 layer tiles into a sparse Direct3D 11 `Texture2DArray` page pool (`gpu_playback_vram_mb=0` auto-caps to half of dedicated VRAM, clamped to 1–2 GB; plus `gpu_playback_lut_vram_mb=32` for 1D/3D correction and proofing LUTs; automatically reclaimed after 45 seconds of idle, 20 seconds under mild memory pressure, or 5 seconds under critical memory pressure, and freed immediately on Stock Mode or toggle off). **GPU Timeline** caches Timeline strips and overscan surfaces on the shared Direct3D 11 device (`gpu_timeline_vram_mb=64`, automatically reclaimed after 45 seconds of idle). **GPU keyframe transforms** caches unmodified 8-bit layer tiles in a persistent Direct3D 11 `Texture2DArray` pool (`gpu_resample_vram_mb=512`, capped to 25% of dedicated VRAM; automatically reclaimed after 60 seconds of idle or 5 seconds under memory pressure, and freed immediately on Stock Mode or toggle off). Experimental 3D macro-tile FBO batching allocates larger offscreen OpenGL targets (up to `macro_tile_3d_max_dim=4096`) only while rendering 3D layers.

### Tuning for 8 GB RAM or battery-powered laptops

To run closer to stock Clip Studio Paint's footprint, edit `%LOCALAPPDATA%\CSP-Turbo\csp_turbo.ini` (reloads live without restarting):

- Lower `composite_cache_mb` to `256` or `512` and `tile_slab_pool_mb` to `128`.
- Lower `parallel_for_threads` to `4` (or half your physical cores) to reduce fan noise and battery draw.
- Disable **Time-Travel Backup**, **GPU keyframe transforms**, or **3D layer acceleration** in **Window -> CSP Turbo** if you want zero background disk writes or extra GPU memory usage.

## Installation

### Option 1: 1-click GUI installer (recommended)

1. Download `CSP-Turbo-Setup.exe` from the Releases page (or build it locally with `build.ps1 -ReleaseSingleDll -BuildInstaller`).
2. Run `CSP-Turbo-Setup.exe`. It auto-detects your Clip Studio Paint folder, checks binary compatibility, verifies the embedded `CSP-Turbo.dll` SHA-256 hash, unblocks the DLL automatically, and registers an entry in Windows **Installed Apps** for 1-click updates or removal.
3. Click **Install CSP-Turbo**, then click **Launch Clip Studio Paint**. Press `Ctrl+Alt+T` or open **Window -> CSP Turbo** to configure settings.

### Option 2: Manual DLL installation

1. Download the latest `CSP-Turbo-v1.0.3-Win64-CSP5.2.1.zip` from the Releases page and extract `CSP-Turbo.dll`.
2. Right-click `CSP-Turbo.dll`, open **Properties**, and check **Unblock** if Windows displays a security notice at the bottom of the dialog.
3. Copy `CSP-Turbo.dll` into Clip Studio Paint's plugin folder:

```text
C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\PlugIn\PAINT\CSP-Turbo.dll
```

4. Launch Clip Studio Paint. Press `Ctrl+Alt+T` or open **Window -> CSP Turbo** to configure settings.

CSP-Turbo stores settings, backups, actions, and logs automatically in `%LOCALAPPDATA%\CSP-Turbo\`.

### Disable or uninstall

- **Toggle off live:** Press `Ctrl+Alt+Home` or switch **Turbo on** off in **Window -> CSP Turbo**. All custom UI elements and state revert cleanly to stock Clip Studio Paint.
- **Disable before launch:** Create an empty file named `DISABLED` in `%LOCALAPPDATA%\CSP-Turbo\` or next to `CSP-Turbo.dll`.
- **Uninstall:** Run `CSP-Turbo-Setup.exe` (or open Windows **Settings -> Installed Apps -> CSP-Turbo**) and click **Uninstall**, or close Clip Studio Paint and delete `CSP-Turbo.dll` from the `PlugIn\PAINT` folder.

## Features

### Performance

- **Multi-core AVX2 compositing and viewport rendering:** Accelerates layer compositing, viewport pan, zoom, rotate, mipmaps, area-box downscaling (including rotated 2x2 and 3x3 AVX2 downsampling), and color math across multiple CPU cores.
- **Full GPU Animation Playback and interactive GPU canvas (experimental):** Bypasses Clip Studio Paint's blocking CPU playback pre-render and composites eligible animations plus pan, zoom, rotate, and scrub frames directly on Direct3D 11 (all 30 integer blend modes, depth-64 folders, masks, clip-to-below groups, 8-bit and 1-bit monochrome layers, Layer Color and Expression Color, 1D/luma tonal corrections, 3D tetrahedral LUTs and Color Profile Proofing, ProxyFx leaf effects including Border/Watercolor/Tone/Extract Line, Gradient and Image Material layers, 3D/Vector/Text lazy materialization with playback materialize-ahead, pose-keyed 3D VRAM caching and canonical-space 3D pan caching for animated 3D folders, and affine plus projective/perspective keyframe transforms). Uses an exact separable GPU area-box viewport filter and pixel-aligned overlay guides so thin line art and guide lines stay crisp across all zooms and rotation angles, with automatic fallback to stock rendering for unsupported layer types.
- **GPU Timeline (experimental):** Composites the Timeline on the shared Direct3D 11 and DirectComposition host during scrubbing, playback, horizontal and vertical panning, continuous zoom, and Temp Loop handle dragging, with automatic pixel-parity checking against Clip Studio Paint's CPU output and external frame-limiter present coordination so Canvas frames keep priority during rapid scrubbing and playback.
- **Render details beside FPS (experimental):** Displays the active render mode (GPU vs CPU) and per-frame GPU render time next to Clip Studio Paint's playback FPS indicator in the canvas corner.
- **CPU + GPU keyframed animation resampling:** Bit-exact multi-core zero-copy AVX2 bicubic resampling (`11.8x` faster on CPU alone) plus optional persistent-VRAM Direct3D 11 GPU compute offload (`24x-26x` faster cold pre-renders with 100% byte-for-byte pixel parity).
- **Smooth zoom, orbital rotation, and wider double-tap reset:** Optional monitor-matched smooth zoom and rotate, canvas rotation pivoted around the exact point where your drag starts, and **Wider double-tap to reset rotation (experimental)** with a configurable stylus-friendly tap radius (default `36 px`, `8` to `120 px`) while rotating with `R` or `Shift+Space`.
- **Tile and frame caching:** Uses a RAM per-tile cache so timeline playback, scrubbing, and preview reuse untouched 256x256 tiles across frames and re-render only edited tiles.
- **3D layer acceleration:** Adds OpenGL state shadowing, batched macro-tile FBO rendering, AVX2 readback un-premultiply, and 3D tile caching.
- **Brush and input responsiveness:** Removes active-stroke bottlenecks, recovers stale Wintab pen proximity locks, and accelerates stylus and timeline rendering.
- **Faster file and UI operations:** Speeds up `.clip` loading and saving (fast RFC 1951 inflate, AVX2 Adler-32, SQLite tuning, fast swap and undo compression), reduces startup scans, and cuts freezes during copy, paste, undo, and palette dragging.

### Drawing and fill

- **Smart Fill:** Anti-aliased sub-pixel flood fill inside Clip Studio Paint's Fill tool with configurable gap detection (32 to 512 px), soft and textured brush pore rescue for charcoal, pastel, and dry-brush strokes, multi-pocket drag-to-fill support, and interactive post-fill leak fixing with an optional **Gap Fill Suggestions** toggle and multi-hop downstream gap detection. Click or click-and-drag across detected leak rings to close multiple gaps in one pass (stopping paint cleanly along the center of each virtual dam line), hold `Shift` and drag to draw a custom dam, hold `Shift` and click to flip the kept side, hold `Ctrl` and drag to let color through a pinch, or hold `Ctrl+Shift` and click to quick-unfill with transparent or secondary color.
- **Shift-Line Pressure:** Holding `Shift` to draw straight lines captures peak stylus pressure through pen release at the endpoint and interpolates width along the line instead of locking a flat pen-down width, with configurable minimum and maximum pressure bounds and optional modifier-held angle snapping (`Shift+Ctrl` by default, or `Shift+Alt`, with configurable angle steps from 1° to 90°).
- **Per-tool Brush Size Lock:** Adds a native padlock button in a consistent position beside the Brush Size slider in **Tool Property** (including brushes with expandable Brush Size rows) plus an optional toggle hotkey, preventing accidental brush resizing by slider, drag, or shortcut.
- **Undo Tree and Redo Recovery:** Archives overwritten redo branches when you undo and draw something new, so you can restore earlier branches by hotkey or browse them in **Window -> Redo Recovery**.
- **Layer Preview popup:** Briefly displays the active layer's name, folder path, type, blend mode, opacity, and thumbnail when Clip Studio Paint's Layer palette is closed, collapsed, tabbed behind another palette, or hidden with `Tab`. Anchor position, cursor side, and fade speed are configurable.
- **Dim Eye on Empty Layers (experimental):** The eye icon in Clip Studio Paint's Layer palette is drawn dimmed for raster layers that hold no pixels, and for folders where every layer inside is empty, using Clip Studio Paint's own dimmed-eye look. Drawing on the layer brings the eye back to full strength; erasing it back to transparent dims it again. Toggle it in **Window -> CSP Turbo -> General**.

### Workspace and navigation

- **Command Bar Groups:** Save and switch between multiple Command Bar presets from a native pill dropdown on the Command Bar or via hotkey. Your stock default Command Bar stays protected and restores automatically when you switch back to Stock Mode.
- **Side-by-side panel docking:** Drag a docked palette onto the left or right edge of another docked palette to dock them side by side with a draggable vertical resize divider, including recursive nested splits and bottom-panel vertical splits. Split dividers honor Clip Studio Paint's **Fix width/height of palette dock**, and saved splits survive workspace loads and Stock Mode toggles cleanly.
- **Double-Tap Header Bar to Collapse Dock (experimental):** Double-tap the header bar at the top of a left or right palette dock, or the bar on the left edge of a bottom-docked palette, to collapse it the same way Clip Studio Paint's own collapse arrow does. Double-tap the collapsed bar to expand it again. Works with mouse, Wintab pens, and Windows Ink; dragging the bar still moves the palette as before. Toggle it in **Window -> CSP Turbo -> General**.

### Animation and timeline

- **Temporary Timeline Loop Points:** Draggable non-destructive In and Out handles on the Timeline ruler with frame or cel snapping, scoped independently per document and timeline across file tabs.
- **Remember timeline view between tabs (experimental):** Automatically saves and restores each file tab's timeline horizontal/vertical scroll and zoom level when switching between open documents.
- **Canvas playback scrubbing and clicks:** Drag horizontally on the canvas during playback to scrub frames or cels, and configure left-click or right-click playback actions.
- **Timeline modifiers and selection sync:** Adds `Ctrl` and `Alt` folder expand modifiers matching the Layer palette, plus automatic Timeline-to-Layer multi-cel selection sync.

### Automation and crash protection

- **Actions+:** Visual block editor and two-way text scripting engine with live Clip Studio Paint step recording, `if` / `elif` / `else` conditions, compound boolean combiners, loops, tiered layer search, automatic layer-based tool-switching triggers, key-state lifecycle triggers (tap, hold, long hold, release, double-tap), and native **File -> Shortcut Settings...** integration. See [Actions+ script reference](docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md).
- **Bug Reports & Logs (experimental):** One click saves what CSP-Turbo recorded just before a problem as a plain `.txt` file ready to attach to a [GitHub bug report](https://github.com/CLNDSTN-software/csp-turbo/issues/new/choose). Open **Window -> CSP Turbo -> General -> Bug Reports & Logs**, pick a time frame (**Last 1 minute**, **Last 5 minutes**, **Last 15 minutes**, **Last 1 hour**, or **Entire session**), and click **Save log...**. The log covers exactly the chosen time frame up to the moment you clicked, and includes the CSP-Turbo and Clip Studio Paint versions, your CSP-Turbo settings, a performance timeline, freeze spikes, and recent events. Usernames, local folder paths, and artwork or project file names are removed automatically before anything is written. **Open folder** shows the saved file. The recorder keeps everything in memory and never writes to disk or the network until you click Save.
- **Time-Travel Backup and Recovery:** Captures micro-budgeted (`<= 2 ms`) tile snapshots and newly created layer journals as soon as 1 second after pen lift and compacts checkpoints on a low-priority background thread with zero wait cursors or input stalls. Browse snapshots with two-tier full-canvas preview thumbnails in **Window -> Time-Travel History**, protect manual saves with atomic `Ctrl+S` writes, recover non-destructively into a separate `.clip` copy, and optionally turn off Clip Studio Paint's 15-minute auto-recovery freeze.

## Performance metrics

### 1. Layer compositing and blending

**Measured kernel speedup (4K, 10 layers):** `8.9x` to `31.9x` faster across blended, masked, and Light Table passes on 6 threads (`1.9x` to `15.4x` single-threaded). Plain unmasked full-opacity copies stay at `1.0x` because they are already memory-bandwidth bound.

- Replaces Clip Studio Paint's scalar per-pixel integer division loops with bit-exact AVX2 SIMD kernels and precomputed L2 lookup tables, dispatched in parallel strips across CPU cores.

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

### 2. Zoomed-out viewport and canvas navigation

**Measured kernel speedup (4K, 10 layers):** `11.4x` to `43.9x` faster on zoomed-out downsampling passes on 6 threads (`3.9x` to `13.5x` single-threaded).

| Viewport downsample workload (10 layers, 3840x2160) | Stock scalar ref | AVX2 1 thread | AVX2 6 threads | 6-thread speedup |
| --- | --- | --- | --- | --- |
| Zoom-out 50% (2x2) Normal | 202.4 ms | 15.0 ms (13.5x) | 4.6 ms | 43.9x |
| Zoom-out 25% (4x4) Normal | 103.0 ms | 26.7 ms (3.9x) | 9.0 ms | 11.4x |

- Multi-core AVX2 viewport clear, fill, copy, nearest/bilinear/area-box resampling, and batched screen blits cut per-frame CPU overhead while panning, zooming, and rotating.
- Sparse-tile skipping avoids blending empty canvas regions.

### 3. Animation playback, keyframed transforms, and localized edits

**Measured end-to-end speedup:**

- **Full GPU Animation Playback (8K `7680x4320`, 500 layers, 240 frames / 10s @ 24 fps, cold 0 MB VRAM):** Starts playback in `~3-5 ms` (`~113-123 ms` cold time-to-first-frame vs `~29.6 s` CPU pre-render freeze) and sustains `55-58 fps` live (`268-290 fps` headless GPU benchmark), including live 100% zoom (`lod=0`) and 2D-keyframed affine layers.
- **CPU + GPU keyframed pre-render (97-frame, 145-layer 4K keyframed animation cold pre-render, `clear_precache=1`):** `11.8x` faster on CPU alone (`41.27 s -> 3.50 s`) and `24.2x` to `26.4x` faster with persistent-VRAM GPU compute offload (`41.81 s -> 1.73 s` cold VRAM / `1.59 s` warm VRAM), verified byte-for-byte identical across sampled pre-cached frames.

| Cold playback pre-render mode (97 frames, 4K keyframed stack) | Median time | Speedup vs Stock |
| --- | --- | --- |
| Stock Clip Studio Paint | 41.27 s - 41.81 s | 1.0x |
| CSP-Turbo CPU AVX2 (multi-core zero-copy bicubic) | 3.50 s | 11.8x |
| CSP-Turbo GPU compute (true cold, empty VRAM) | 1.73 s | 24.2x |
| CSP-Turbo GPU compute (persistent VRAM cache) | 1.59 s | 26.4x |

- **Per-tile LZ4 composite cache:** Caches composited 256x256 tiles in RAM (up to 2 GB default, automatically trimmed under memory pressure) so looped playback, timeline scrubbing, and localized strokes re-render only modified tiles.
- **Playback pacing:** VSync-aligned presentation and 1 ms timer resolution active during playback reduce frame-pacing jitter and tearing.
- **3D layers (experimental):** OpenGL state shadowing, batched macro-tile FBO rendering, AVX2 readback un-premultiply, and a 3D tile cache (up to 1 GB) skip redundant 3D passes while scrubbing.

### 4. Disk swap, file I/O, and background backups

**Improvement:** Up to `80x` fewer swap file syscalls per 1.25 MB slab and `<= 2 ms` UI-thread backup slices instead of multi-second auto-recovery freezes.

- **Contiguous swap I/O coalescing (`SWP_0`):** Merges contiguous 16 KB tile slots inside each 1.25 MB swap slab into a single `ReadFile` or `WriteFile` call under Clip Studio Paint's global swap lock (collapsing up to 80 separate syscalls into 1).
- **Memory-pressure protection:** Samples Clip Studio Paint's `MemCheck` threshold every 200 ms and trims CSP-Turbo caches first so Clip Studio Paint avoids swap-file thrashing.
- **Faster `.clip` loading and saving:** Uses fast zero-alloc RFC 1951 inflate, AVX2 Adler-32 checksums, sequential file-read hints, SQLite page caching and WAL tuning, and faster undo/swap compression.
- **Invisible 1-second backups:** Replaces Clip Studio Paint's blocking 15-minute full-file auto-recovery save with `<= 2 ms` UI-thread tile capture ~1 second after pen lift plus low-priority background SQLite WAL writes.

### 5. UI responsiveness (copy, paste, undo, and palette dragging)

**Improvement:** Cuts Win32 invalidation storms, redundant UI rebuilds, and repeated database lookups that cause hitches during copy, paste, undo, and window dragging.

- Coalesces burst `InvalidateRect` calls, tooltip floods, and cascading Tool Property panel rebuilds.
- Caches repeated GDI text rendering and measurement, monitor DPI queries, `RTDynamicCast` lookups, and SQLite preference and schema checks.
- Isolates Timeline UI drawing from canvas dirty flags and bounds background work so active brush strokes and Timeline panning do not stall.

### Benchmark methodology and real-world note

- All millisecond numbers above come from a single run of `.\cpp\csp_turbo\build\csp_turbo_tests.exe` on an 8-core, 16-thread Windows x64 desktop CPU (6 worker threads). Both sides compile with MSVC `/O2`; the reference side runs Clip Studio Paint's scalar formulas (`kernels_ref.obj`), and the CSP-Turbo side runs `/O2 /arch:AVX2` (`kernels_avx2.obj`). Every blend kernel passes 0-ULP bit-exact verification across all 65,536 `(src_alpha, dst_alpha)` pairs before timing (~82.9 million pixel blends per case).
- Run `.\cpp\csp_turbo\build\csp_turbo_tests.exe` after building from source to measure these kernels on your own CPU.
- **Real-world frame speedups are smaller than isolated kernel numbers.** Live Clip Studio Paint sessions also spend time in brush dab generation, GDI presentation, Windows DWM composition, tablet input dispatch, and UI updates. Formal end-to-end A/B frame benchmarks across diverse canvases and hardware have not yet been published.

## Default keyboard shortcuts

All shortcuts are active only while Clip Studio Paint has focus and can be changed in **Window -> CSP Turbo** or `csp_turbo.ini`.

| Shortcut | Action |
| --- | --- |
| `Ctrl+Alt+T` | Open or toggle **Window -> CSP Turbo** |
| `Ctrl+Alt+Home` | Toggle CSP-Turbo on or off live |
| `Ctrl+Alt+Insert` | Force a canvas render refresh |
| `Ctrl+Shift+X` | Restore the latest archived Redo Recovery branch |
| `Ctrl+Alt+L` | Toggle Temporary Timeline Loop Points |
| `Ctrl+Alt+G` | Cycle to the next Command Bar group |
| `Ctrl+Alt+End` | Save a 30-second hotspot diagnostic capture (developer builds only) |

## Native panels

Every CSP-Turbo window registers as a native dockable Clip Studio Paint palette in the **Window** menu and follows Clip Studio Paint's Dark and Light themes live:

- **Window -> CSP Turbo** (streamlined **Tools**, **Performance**, and **General** tabs with folding sections and a pinned **Turbo on** and **Refresh canvas** bar)
- **Window -> Redo Recovery**
- **Window -> Time-Travel History**
- **Window -> Actions+ Studio**
- **Window -> My Actions+**

## Documentation

| Document | Contents |
| --- | --- |
| [docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md](docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md) | Complete Actions+ scripting language, all 33 blocks, all 70+ live state keys, triggers, operators, functions, validator rules, and recipes. |
| [docs/CSP_VERSION_MIGRATION_PLAYBOOK.md](docs/CSP_VERSION_MIGRATION_PLAYBOOK.md) | Symbol-map architecture, struct offset verification, and checklist for migrating to new Clip Studio Paint releases. |
| [docs/running_file_history_design.md](docs/running_file_history_design.md) | Architecture of the WAL tile journal and `.clip` splicer behind Time-Travel History. |
| [CHANGELOG.md](CHANGELOG.md) | Release history and changes. |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Build instructions, automated guardrails, test suite, and pull request checklist. |
| [SECURITY.md](SECURITY.md) | Security guarantees, privacy boundaries, and vulnerability reporting. |

## Repository layout

| Path | Purpose |
| --- | --- |
| `cpp/csp_turbo/` | C++20 plugin source, loader shim, unit and parity tests (`csp_turbo_tests.exe`), and `build.ps1`. |
| `profiles/` | SHA-256-pinned symbol and struct-offset maps (`csp_<sha8>.map`) and migration reference snapshots. |
| `docs/` | Actions+ script reference and internal engineering docs. |
| `specs/` | Technical design specifications. |
| `scripts/` | Build verifier (`verify_csp_turbo_dll.py`), symbol map generator (`build_csp_symbol_map.py`), migration helpers, and history recovery CLI. |
| `VERSION` | Base version string stamped into dev (`X.Y.Z_dev_N`) and release (`X.Y.Z`) builds. |
| `csp_turbo.ini` | Default live-reloading configuration template. |

## Building from source

Building requires Windows x64, Visual Studio 2022 or newer with the Desktop C++ x64 build tools, PowerShell (`pwsh`), and Python 3 (`py -3`).

### Standalone single-file release build and 1-click installer

Produces a self-contained `bin\CSP-Turbo.dll` with the verified symbol map embedded, OS-only DLL imports, and no hot-reload shim or developer tab, plus the standalone `bin\CSP-Turbo-Setup.exe` 1-click GUI installer (compresses `CSP-Turbo.dll` inside the executable with Windows native LZMS).

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1 -ReleaseSingleDll -BuildInstaller
.\bin\CSP-Turbo-Setup.exe --self-test | Out-Host
.\cpp\csp_turbo\build\csp_turbo_tests.exe
py -3 .\scripts\verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --isolated
```

### Developer hot-reload build

Produces `bin\CSP-Turbo-Core.dll`, the loader shim `cpp\csp_turbo\build\CSP-Turbo.dll`, and unit tests. Each developer build stamps `{VERSION}_dev_{build}` automatically so live hot-reloads remain traceable.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1
.\cpp\csp_turbo\build\csp_turbo_tests.exe
py -3 .\scripts\verify_csp_turbo_dll.py
```

## Known issues and caveats

CSP-Turbo is an early public release and has not been fully tested across every system, drawing tablet driver, or Clip Studio Paint workflow. Certain features may be unstable, buggy, or stop working cleanly in edge cases. Bug reports are strongly encouraged.

- **Experimental toggles:** Settings tagged **experimental** in **Window -> CSP Turbo** are enabled by default so issues surface early. If a specific tool or optimization causes glitches or lag, turn off that individual toggle or press `Ctrl+Alt+Home` to switch back to stock Clip Studio Paint immediately.
- **Clip Studio Paint version lock:** CSP-Turbo currently targets Clip Studio Paint `5.2.1.0` (Windows x64) only. If you update Clip Studio Paint to a newer build, CSP-Turbo drops into safe stock passthrough until a verified symbol map exists for the new version.
- **Smart Fill edge cases:** Stock Fill options such as vector-path boundaries and stop-color lists fall back to stock Clip Studio Paint Fill. Very soft or textured brushes, hairline gaps, and tight acute corners may still show occasional overfill or slight edge mismatch.
- **Time-Travel Backup timing and previews:** Pixel strokes on raster layers are captured as soon as 1 second after pen lift, while purely structural edits (new layers, vector changes, timeline edits) capture at the next idle checkpoint (default 10 seconds) or on manual save. Treat Time-Travel History as an extra safety net alongside normal `Ctrl+S` saves, not a replacement for backups.
- **Workspace UI customization:** Side-by-side panel docking and Command Bar Groups modify live Clip Studio Paint UI layouts. Unusual multi-monitor DPI setups or heavily customized workspaces may occasionally hit layout quirks; toggling Turbo off (`Ctrl+Alt+Home`) reverts back to stock state.
- **Dim Eye on Empty Layers:** Vector, text, 3D, paper, fill, gradient, tone, and correction layers always keep a full-strength eye. The eye updates after each finished stroke or edit rather than during the stroke, and it uses the same dimmed look Clip Studio Paint shows for layers inside a hidden folder.
- **GPU Playback and GPU Timeline:** Complex unsupported effects or B-spline mesh warps automatically fall back to stock CPU rendering, and turning off **GPU playback renderer** or **GPU Timeline** under **Performance** immediately restores stock CPU rendering.
- **Shift-Line angle snap shortcut:** By default, **Angle snap while holding modifier** (`Shift+Ctrl`) overrides Clip Studio Paint's default `Shift+Ctrl` Select Layer shortcut on brush tools so straight-line angle snapping works cleanly. Switch the modifier to `Alt` or disable angle snapping under **Tools -> Shift-Line Pressure** if you prefer stock `Shift+Ctrl`.
- **3D layer GPU variance:** Experimental 3D layer OpenGL optimizations may behave differently across GPU vendors and drivers. If 3D objects render incorrectly, disable 3D acceleration under **Performance** in **Window -> CSP Turbo**.
- **Reporting bugs:** Open an issue using the **Bug report** template on GitHub with your CSP-Turbo version, Clip Studio Paint version, steps to reproduce, whether `Ctrl+Alt+Home` (Stock Mode) resolves it, and any relevant log from `%LOCALAPPDATA%\CSP-Turbo\logs\`.

## Safety and privacy

- **Offline only:** CSP-Turbo makes zero network connections and collects zero telemetry.
- **Bug report logs stay on your PC:** The **Bug Reports & Logs** recorder lives only in memory. A log file is written only when you click **Save log...**, only where you choose, and with usernames, local paths, and artwork file names redacted. Nothing is ever uploaded; you decide whether to attach the file to a GitHub issue.
- **OS-only imports & strict W^X:** Release builds link only standard Windows system DLLs, strip all developer profiling/subprocess APIs, embed standard Windows `VS_VERSION_INFO` metadata with a valid PE checksum, and lock hook trampolines to `PAGE_EXECUTE_READ` (verified automatically by `scripts/verify_csp_turbo_dll.py`).
- **Non-destructive:** `CLIPStudioPaint.exe` is never modified on disk, and Time-Travel crash recovery always writes to a new `.clip` file instead of overwriting your original document.
- **Boot crash-loop guard:** If a crash occurs inside CSP-Turbo within 15 seconds of launch, the next startup skips hooks automatically and logs a diagnostic stack trace.
- **Windows Defender / antivirus false positives:** Because CSP-Turbo is an unsigned native C++ plugin that hooks Clip Studio Paint functions in memory (`VirtualProtect`) and listens for optional tool hotkeys (`GetAsyncKeyState`), Windows Defender SmartScreen or cloud ML heuristics may occasionally flag a newly released unsigned binary as a false positive. Every release publishes exact SHA-256 checksums, all source code is public under MIT, and you can build the identical standalone `CSP-Turbo.dll` yourself locally with `build.ps1 -ReleaseSingleDll`.

## License

MIT License. See [LICENSE](LICENSE).
