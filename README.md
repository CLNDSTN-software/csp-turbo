# CSP-Turbo

Performance accelerator and workflow extension plugin for Clip Studio Paint (Windows x64).

CSP-Turbo loads from Clip Studio Paint's plugin folder as a standard reversible runtime plugin. It never modifies `CLIPStudioPaint.exe` on disk and verifies the host binary SHA-256 against a versioned symbol map before attaching any hooks.

## Features

### Performance
- Multi-core AVX2 layer compositing and viewport pan, zoom, and rotate.
- Monitor-matched smooth zoom and rotate, plus orbital rotation around where your drag starts.
- RAM frame and per-tile cache (SLRU) so Render Preview, timeline playback, and scrubbing reuse untouched 256x256 tiles across frames and only re-render tiles you actually edit.
- Accelerated brush strokes, 3D layer OpenGL state shadowing and readback, Timeline rendering, tear-free VSync playback, and high-precision playback timing.
- Faster `.clip` loading and saving (fast RFC 1951 inflate, AVX2 Adler-32, SQLite tuning, fast undo/swap compression), faster startup, and lower UI lag on palette dragging, copy, paste, and undo.

### Drawing and Fill
- **Smart Fill:** Anti-aliased sub-pixel flood fill with gap closing and interactive post-fill leak fixing (click leak rings to seal and unfill, `Shift + drag` to draw a custom dam, `Shift + click` to flip the kept side, `Ctrl + drag` to let color through a pinch) directly inside Clip Studio Paint's Fill tool.
- **Shift-Line Per-Point Pressure:** Holding `Shift` to draw straight lines responds to stylus pressure at each point along the line, with configurable min and max pressure clamp options.
- **Per-Tool Brush Size Lock:** Native lock icon right next to the Brush Size slider in Tool Property so you can lock individual tools against accidental resizing by hotkey, slider, or drag.
- **Undo Tree / Redo Recovery:** Archives overwritten redo branches when you undo and draw again so you can recover steps by hotkey or browse and swap branches without losing current strokes.
- **Layer Preview Popup:** Briefly shows the selected layer's name, folder path, kind, blend mode, opacity, and thumbnail when Clip Studio Paint's Layer palette is hidden (closed, collapsed, tabbed behind, or Tab-hidden), with configurable screen/cursor-side placement and fade speed.

### Workspace and Navigation
- **Command Bar Groups:** Maintain multiple custom Command Bar presets and switch between them from a native pill dropdown on the Command Bar or via hotkey.
- **Side-by-Side Panel Docking (Vertical Dividers):** Drag any docked panel onto the left or right edge of another docked panel to dock them side by side with a draggable vertical resize divider.

### Animation and Timeline
- **Temporary Loop Points:** Non-destructive draggable In and Out handles on the Timeline ruler with frame or cel snapping.
- **Canvas Playback Scrubbing & Clicks:** Drag sideways on the canvas during playback to scrub frames or cels, and click to pause or jump.
- **Timeline Modifiers & Selection Sync:** `Ctrl`/`Alt` folder expand modifiers matching the Layer palette, plus automatic Timeline-to-Layer multi-cel selection sync.

### Safety and Automation
- **Actions+:** Visual block editor and script runner for auto-actions with live Clip Studio Paint step recording, `If` conditions, loops, layer search, and triggers on layer selection, cel changes, open, save, or shortcuts.
- **Invisible 1-Second Time-Travel Backup & Crash Recovery:** Captures micro-budgeted (`<= 2 ms`) tile snapshots as soon as 1 second after pen lift and compacts checkpoints on a low-I/O background thread with zero wait cursors, freezes, or input blocking, plus atomic `Ctrl+S` save protection, crash recovery into a separate copy, and optional suppression of Clip Studio Paint's freezing 15-minute auto-recovery.

### Native Clip Studio Paint Panels
All panels register as native dockable Clip Studio Paint palettes in the `Window` menu and sync live with Clip Studio Paint's Dark and Light themes:
- `Window -> CSP Turbo` (streamlined `Tools`, `Performance`, and `General` tabs with folding sections and a pinned `Turbo on` / `Refresh canvas` bar)
- `Window -> Redo Recovery`
- `Window -> Time-Travel History`
- `Window -> Actions+ Studio` and `Window -> My Actions+`

## Directory Layout

| Path | Purpose |
| --- | --- |
| `cpp/csp_turbo/` | C++20 plugin source (`CSP-Turbo-Core.dll`, loader shim `CSP-Turbo.dll`, unit and parity tests, and `build.ps1`). |
| `profiles/` | Versioned SHA-256-pinned symbol and struct-offset maps (`csp_<sha8>.map`) and migration references. |
| `docs/` | Architecture guides, Actions+ scripting reference, and CSP version migration playbook. |
| `specs/` | Technical design specifications. |
| `scripts/` | Build verifier (`verify_csp_turbo_dll.py`), symbol map builder (`build_csp_symbol_map.py`), version migration helper (`migrate_csp_version.py`), and history recovery CLI (`csp_history_recover.py`). |
| `csp_turbo.ini` | Default live-reloading plugin configuration. |

## Building from Source (Windows x64 / MSVC)

Requires Visual Studio 2022 or newer with the Desktop C++ x64 build tools, PowerShell (`pwsh`), and Python 3 (`py -3`).

### Single-file end-user release (`bin/CSP-Turbo.dll`)

Embeds the verified symbol map directly into one standalone DLL with no external runtime dependencies, no hot-reload shim, and no Developer section.

```powershell
# Build standalone single-file bin\CSP-Turbo.dll + unit tests
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1 -ReleaseSingleDll

# Run unit and bit-exact parity tests
.\cpp\csp_turbo\build\csp_turbo_tests.exe

# Verify hook prologues, OS-only imports, and isolated 1-file LoadLibrary smoke test
py -3 .\scripts\verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --isolated
```

### Developer hot-reload build (`bin/CSP-Turbo-Core.dll` + loader shim)

```powershell
# Build CSP-Turbo-Core.dll (bin\), loader shim CSP-Turbo.dll (cpp\csp_turbo\build\), and unit tests
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1

# Verify hook prologues against installed CLIPStudioPaint.exe
py -3 .\scripts\verify_csp_turbo_dll.py
```

## Installation (1 File)

1. Copy the single `CSP-Turbo.dll` (built with `-ReleaseSingleDll`) into your Clip Studio Paint plugin folder:
   `C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\PlugIn\PAINT\CSP-Turbo.dll`
2. Launch Clip Studio Paint. Press `Ctrl+Alt+T` or open `Window -> CSP Turbo` to configure settings. Settings, backups, actions, and logs are saved automatically under `%LOCALAPPDATA%\CSP-Turbo\`.
3. To disable CSP-Turbo without removing the DLL, create an empty file named `DISABLED` in `%LOCALAPPDATA%\CSP-Turbo\` (or next to `CSP-Turbo.dll`), or turn Turbo off in the panel. To uninstall, delete `CSP-Turbo.dll`.
