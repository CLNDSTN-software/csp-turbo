# CSP-Turbo

Performance accelerator and workflow plugin for Clip Studio Paint on Windows x64.

CSP-Turbo loads from Clip Studio Paint's plugin folder as a single reversible runtime DLL. It never modifies `CLIPStudioPaint.exe` on disk. Before attaching any hook, it checks the host binary's SHA-256 hash against an embedded version map and falls back to stock Clip Studio Paint if the binary does not match.

> **Early public release:** CSP-Turbo has not been fully tested across all hardware, tablet drivers, or workflows and may be unstable. Some features (especially those marked **experimental** in **Window -> CSP Turbo**) may be buggy or behave unexpectedly. Keep regular backups of important `.clip` files, toggle Turbo off anytime with `Ctrl+Alt+Home`, and please file bug reports on the **Issues** tab.
>
> Built with AI. CSP-Turbo is an independent open-source project and is not affiliated with or endorsed by CELSYS, Inc.

## Requirements

- Windows 10 or Windows 11 (64-bit, x64 CPU with AVX2 support)
- Clip Studio Paint `5.2.1.0` (Windows x64)

If you update Clip Studio Paint to a newer version that does not have a verified symbol map yet, CSP-Turbo starts in safe stock passthrough mode so Clip Studio Paint opens normally.

## Installation

1. Download the latest `CSP-Turbo-v1.0.0-Win64-CSP5.2.1.zip` from the Releases page and extract `CSP-Turbo.dll`.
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
- **Uninstall:** Close Clip Studio Paint and delete `CSP-Turbo.dll` from the `PlugIn\PAINT` folder.

## Features

### Performance

- **Multi-core AVX2 compositing and viewport rendering:** Accelerates layer compositing, viewport pan, zoom, rotate, mipmaps, and color math across multiple CPU cores.
- **Smooth zoom and orbital rotation:** Optional monitor-matched smooth zoom and rotate, plus canvas rotation pivoted around the exact point where your drag starts.
- **Tile and frame caching:** Uses a RAM per-tile cache so timeline playback, scrubbing, and preview reuse untouched 256x256 tiles across frames and re-render only edited tiles.
- **3D layer acceleration:** Adds OpenGL state shadowing, batched macro-tile FBO rendering, AVX2 readback un-premultiply, and 3D tile caching.
- **Brush and input responsiveness:** Removes active-stroke bottlenecks, recovers stale Wintab pen proximity locks, and accelerates stylus and timeline rendering.
- **Faster file and UI operations:** Speeds up `.clip` loading and saving (fast RFC 1951 inflate, AVX2 Adler-32, SQLite tuning, fast swap and undo compression), reduces startup scans, and cuts freezes during copy, paste, undo, and palette dragging.

### Drawing and fill

- **Smart Fill:** Anti-aliased sub-pixel flood fill with soft-brush edge matching, gap closing, and interactive post-fill leak fixing directly inside Clip Studio Paint's Fill tool. Click a detected leak ring to seal and unfill, hold `Shift` and drag to draw a custom dam, hold `Shift` and click to flip the kept side, or hold `Ctrl` and drag to let color through a pinch.
- **Shift-Line per-point pressure:** Holding `Shift` to draw straight lines reads stylus pressure at each point along the line instead of locking a flat width, with configurable minimum and maximum pressure bounds.
- **Per-tool Brush Size lock:** Adds a native lock icon beside the Brush Size slider in **Tool Property** so individual tools cannot be resized by accident via slider, drag, or hotkey.
- **Undo Tree and Redo Recovery:** Archives overwritten redo branches when you undo and draw something new, so you can restore earlier branches by hotkey or browse them in **Window -> Redo Recovery**.
- **Layer Preview popup:** Briefly displays the active layer's name, folder path, type, blend mode, opacity, and thumbnail when Clip Studio Paint's Layer palette is closed, collapsed, tabbed behind another palette, or hidden with `Tab`. Anchor position, cursor side, and fade speed are configurable.

### Workspace and navigation

- **Command Bar Groups:** Save and switch between multiple Command Bar presets from a native pill dropdown on the Command Bar or via hotkey. Your stock default Command Bar stays protected and restores automatically when you switch back to Stock Mode.
- **Side-by-side panel docking:** Drag a docked palette onto the left or right edge of another docked palette to dock them side by side with a draggable vertical resize divider.

### Animation and timeline

- **Temporary Timeline Loop Points:** Draggable non-destructive In and Out handles on the Timeline ruler with frame or cel snapping.
- **Canvas playback scrubbing and clicks:** Drag horizontally on the canvas during playback to scrub frames or cels, and configure left-click or right-click playback actions.
- **Timeline modifiers and selection sync:** Adds `Ctrl` and `Alt` folder expand modifiers matching the Layer palette, plus automatic Timeline-to-Layer multi-cel selection sync.

### Automation and crash protection

- **Actions+:** Visual block editor and two-way text scripting engine with live Clip Studio Paint step recording, `if` / `elif` / `else` conditions, compound boolean combiners, loops, tiered layer search, key-state lifecycle triggers (tap, hold, long hold, release, double-tap), and native **File -> Shortcut Settings...** integration. See [Actions+ script reference](docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md).
- **Invisible 1-second Time-Travel backup and crash recovery:** Captures micro-budgeted (`<= 2 ms`) tile snapshots as soon as 1 second after pen lift and compacts checkpoints on a low-priority background thread with zero wait cursors or input stalls. Includes atomic `Ctrl+S` save protection, non-destructive recovery into a separate `.clip` copy, and optional suppression of Clip Studio Paint's 15-minute auto-recovery freeze.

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
| `Ctrl+Alt+End` | Save a 30-second hotspot diagnostic capture |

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

### Standalone single-file release build

Produces a self-contained `bin\CSP-Turbo.dll` with the verified symbol map embedded, OS-only DLL imports, and no hot-reload shim or developer tab.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1 -ReleaseSingleDll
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
- **Time-Travel Backup timing:** Pixel strokes on raster layers are captured as soon as 1 second after pen lift, while purely structural edits (new layers, vector changes, timeline edits) capture at the next idle checkpoint (default 10 seconds) or on manual save. Treat Time-Travel History as an extra safety net alongside normal `Ctrl+S` saves, not a replacement for backups.
- **Workspace UI customization:** Side-by-side panel docking and Command Bar Groups modify live Clip Studio Paint UI layouts. Unusual multi-monitor DPI setups or heavily customized workspaces may occasionally hit layout quirks; toggling Turbo off (`Ctrl+Alt+Home`) reverts back to stock state.
- **3D layer GPU variance:** Experimental 3D layer OpenGL optimizations may behave differently across GPU vendors and drivers. If 3D objects render incorrectly, disable 3D acceleration under **Performance** in **Window -> CSP Turbo**.
- **Reporting bugs:** Open an issue using the **Bug report** template on GitHub with your CSP-Turbo version, Clip Studio Paint version, steps to reproduce, whether `Ctrl+Alt+Home` (Stock Mode) resolves it, and any relevant log from `%LOCALAPPDATA%\CSP-Turbo\logs\`.

## Safety and privacy

- **Offline only:** CSP-Turbo makes zero network connections and collects zero telemetry.
- **OS-only imports:** Release builds link only standard Windows system DLLs (verified automatically by `scripts/verify_csp_turbo_dll.py`).
- **Non-destructive:** `CLIPStudioPaint.exe` is never modified on disk, and Time-Travel crash recovery always writes to a new `.clip` file instead of overwriting your original document.
- **Boot crash-loop guard:** If a crash occurs inside CSP-Turbo within 15 seconds of launch, the next startup skips hooks automatically and logs a diagnostic stack trace.

## License

MIT License. See [LICENSE](LICENSE).
