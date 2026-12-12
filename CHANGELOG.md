# Changelog

All notable changes to CSP-Turbo are documented in this file.

## [1.0.1] - 2026-12-12

Performance, GPU compute offload, Smart Fill, Brush Size Lock, and Time-Travel History preview release for Clip Studio Paint `5.2.1.0` (Windows x64).

### Performance
- **Fast keyframe transforms (`exp_bicubic_resample_avx2`, Engine 81 / 81b, #9):** Bit-exact multi-core zero-copy AVX2+FMA3 Keys (`a=-1.0`) 4x4 bicubic resampler with 64-bit integer mixed-alpha accumulation, lock-free `TileEntry::LockRead` tile pinning, and pre-render leaf worker pool warming (`41.27 s -> 3.50 s`, `11.8x` faster than stock Clip Studio Paint on CPU alone).
- **GPU keyframe transforms (`exp_gpu_bicubic_resample`, Engine 81c, #10):** Persistent-VRAM D3D11 compute offload backed by a `Texture2DArray<R32_UINT>` tile pool (up to 512 MB VRAM), pure-INT32 SM5.0 HLSL compute shader (zero FP64), linearizable `TileEntry::UnlockWrite` epoch invalidation, and a 32-slot decoded-layer prefetch ring (`41.81 s -> 1.73 s` true-cold / `1.59 s` persistent-VRAM, `24x-26x` faster than stock Clip Studio Paint with 100% byte-for-byte parity).

### Bug fixes and improvements
- **Time-Travel History snapshot previews (#3, fixes #1):** Captures per-commit live canvas thumbnails (`<= 2 ms` UI micro-budget, off-thread PNG encoding into `preview_blobs`), updates embedded `CanvasPreview` inside `bg_compact` and recovered `.clip` files, synthesizes previews for legacy pre-upgrade commits, and keys the hover preview LRU cache per commit.
- **Brush Size Lock (#4, fixes #2):** Fixed x64 sret ABI mismatch calling `PWToolManager::GetMainToolMgr`, fixed shared `common_vdata` brush size bypass, and added Windows Ink / stylus double-toggle deduplication on the padlock icon.
- **Smart Fill open-gap detection and large gaps up to 512 px (#6, fixes #5):** Snapshots exact Stage-2 `lab0` masks so anti-aliased, soft, pencil, and tapered strokes are no longer erased from gap walls; upgrades bottleneck clearance to `uint16_t` AVX2 up to `512 px`; adds **Detect gaps up to** (`smart_fill_max_gap_px`, `32-512 px`, default `120 px`) in **Tools -> Smart Fill**; fixes parallel gap peeling, centered markers, and HiDPI main-canvas viewport alignment.
- **Smart Fill soft textured brush strokes (#8, fixes #7):** Upgrades Stage-2 `rescueTrappedZeroSpecks()` with D4-symmetric, tile-invariant two-tier relative-contrast pore rescue and non-domino isolation checks so charcoal, pastel, and dry-brush strokes fill cleanly without jagged unfilled patches.

### Verification
- `csp_turbo_tests.exe`: `ALL TESTS PASSED BIT-EXACT!` (including Engine 81/81b/81c GPU & CPU bit-exact parity, Smart Fill Section 1-7 + textured pore rescue 6j, Brush Size Lock sret/stylus, and Time-Travel History preview suites).
- `verify_csp_turbo_dll.py --isolated`: `160/160` 5.2.1.0 hooks, static guardrails, OS-only imports, and isolated single-file `LoadLibrary` smoke test passed.

## [1.0.0] - 2026-12-11

Initial public release for Clip Studio Paint `5.2.1.0` (Windows x64).

### Performance
- Multi-core AVX2 layer compositing, mipmap generation, color math, and viewport pan, zoom, and rotate.
- Monitor-matched smooth zoom and rotate, plus orbital canvas rotation pivoted around the drag-start point.
- Per-tile RAM composite cache so timeline playback, scrubbing, and preview reuse untouched 256x256 tiles across frames and re-render only edited tiles.
- Hybrid 3D layer acceleration with OpenGL state shadowing, batched macro-tile FBOs, AVX2 readback un-premultiply, and 3D tile caching.
- Active-stroke brush fast paths, stale Wintab pen proximity recovery, and lock-free UI/Timeline rendering optimizations.
- Faster `.clip` loading and saving (fast RFC 1951 inflate, AVX2 Adler-32, SQLite tuning, fast swap/undo compression) and copy, paste, and undo freeze elimination.

### Drawing and fill
- **Smart Fill:** Anti-aliased sub-pixel flood fill with soft-brush edge matching, gap closing, and interactive post-fill leak fixing (click leak rings to seal and unfill, `Shift + drag` custom dam, `Shift + click` flip kept side, `Ctrl + drag` let color through a pinch).
- **Shift-Line per-point pressure:** Interpolates stylus pressure at each point along Shift-constrained straight lines with configurable min and max pressure bounds.
- **Per-tool Brush Size lock:** Native lock button next to the Brush Size slider in **Tool Property**.
- **Undo Tree / Redo Recovery:** Preserves overwritten redo branches in a native dockable **Window -> Redo Recovery** panel with hotkey restore (`Ctrl+Shift+X`).
- **Layer Preview popup:** Configurable floating preview of the active layer whenever Clip Studio Paint's Layer palette is hidden.

### Workspace, timeline, and automation
- **Command Bar Groups:** Multiple named Command Bar presets with a native pill dropdown, hotkey cycling (`Ctrl+Alt+G`), protected Stock Default snapshot, and full Stock Mode revert.
- **Side-by-side panel docking:** Dock palettes left or right of another docked palette with a draggable native vertical resize divider.
- **Temporary Timeline Loop Points:** Draggable In and Out loop handles on the Timeline ruler (`Ctrl+Alt+L`).
- **Canvas playback scrubbing and click actions:** Drag horizontally on the canvas during playback to scrub frames or cels.
- **Timeline modifiers and selection sync:** `Ctrl` and `Alt` folder expand modifiers plus automatic Timeline-to-Layer multi-cel selection sync.
- **Actions+:** Visual block editor (**Window -> Actions+ Studio**) and run panel (**Window -> My Actions+**) with live recording, 33 block commands, 70+ live state keys, 10 trigger types including key-state lifecycles, two-way Script View with live syntax validation, and native **File -> Shortcut Settings...** integration.
- **Invisible 1-second Time-Travel backup and crash recovery:** Micro-budgeted (`<= 2 ms`) tile snapshots as soon as 1 second after pen lift, background WAL compaction, atomic `Ctrl+S` save protection, and non-destructive `.clip` recovery in **Window -> Time-Travel History**.

### Packaging and safety
- Standalone single-file `CSP-Turbo.dll` distribution with embedded SHA-256-verified symbol map, OS-only DLL imports, and automatic stock passthrough on unrecognized Clip Studio Paint versions.
- Automatic `X.Y.Z_dev_N` development build versioning and clean `X.Y.Z` release versioning driven from root `VERSION`.
- Automated static guardrail checks and isolated 1-file `LoadLibrary` verification in `scripts/verify_csp_turbo_dll.py` plus unit and parity test suite (`csp_turbo_tests.exe`).

### Known issues and caveats
- This is an initial public release and has not been fully tested across all hardware, tablet drivers, or workflows. Some features (particularly toggles tagged **experimental**) may be unstable or buggy.
- Targets Clip Studio Paint `5.2.1.0` (Windows x64) only; other versions automatically boot in stock passthrough mode.
- Smart Fill vector-path and stop-color options fall back to stock Fill, and soft-brush or tight-corner edge cases may still occur.
- Time-Travel Backup captures raster strokes ~1 second after pen lift and structural edits at the next idle checkpoint (10 s default); keep normal `.clip` saves alongside it.
- Time-Travel History (File Recovery) snapshot preview thumbnails may display an outdated or incorrect preview image.
- Bug reports are encouraged on GitHub Issues with reproduction steps and logs from `%LOCALAPPDATA%\CSP-Turbo\logs\`.
