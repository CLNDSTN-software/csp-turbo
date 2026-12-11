# Changelog

All notable changes to CSP-Turbo are documented in this file.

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
