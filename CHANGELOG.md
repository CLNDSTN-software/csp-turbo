# Changelog

All notable changes to CSP-Turbo are documented in this file.

## [1.0.7] - 2026-12-23

Stability, GPU reliability, Actions+ recording, and Time-Travel History release for Clip Studio Paint `5.2.1.0` (Windows x64).

### New
- **GPU / CPU drawing switch and automatic graphics self-test (#188):**
  - Adds **GPU** and **CPU** buttons under **Window -> CSP Turbo -> Performance** (`Draw the canvas with`, `gpu_rendering=1`) to turn all GPU engines off right away without restarting, free video memory, and keep individual GPU checkboxes as you left them.
  - Runs a CPU-reference self-test on the graphics card before the first GPU canvas frame (34 tiles across all 30 blend modes, masks, folders, and clip groups) and before GPU keyframe transforms (4 bit-exact cases). If the card draws wrong pixels, crashes, uses a software renderer, or hits repeated driver failures (`gpu_fallback_faults=3` in `gpu_fallback_window_min=10` min), drawing switches to CPU for the session and shows the reason in the panel.
  - Enforces complete GPU frames (`gpu_playback_complete_frames=1`) so frames finish missing or stale tiles before display or fall back to CPU, and refreshes GPU Timeline tracks on edits, track folds, theme changes, or document switches (demoting the Timeline to CPU after 3 failed presents or 5 unsettled handoffs). Uses smaller integrated-graphics VRAM budgets (up to 768 MB for GPU playback and 128 MB for GPU keyframe transforms, counted inside Clip Studio Paint's memory limit) and releases GPU pools at the next pause when Windows reports video memory over budget.
- **Actions+ pen dynamics and light table recording (#191):**
  - Records and plays back tool pen dynamics (pen pressure, tilt, velocity, random, their minimums, tilt maximum, and curves via `fx:1:` values on `tool.prop.<id>`), collapsing curve-point drags into one readable step and lifting the 255-character step-editor truncation limit.
  - Records and plays back Animation cels light table appearance settings (`lighttable.color_mode`, `lighttable.color`, `lighttable.sub_color`, `lighttable.opacity`, and `lighttable.overall_opacity`) with native undo support.
  - Waits for any active stroke to finish before running pen dynamics or light table steps, refuses unsafe or unsupported targets (missing tool option, selected canvas object, shared/aliased holder, or no selected light table image for per-image keys), reads back every change, and restores prior dynamics on mismatch. Brush tip images, text settings, the contour paint curve, and which light table image was selected are not recorded.

### Fixes and reliability
- **Drawing crash guard and working crash dumps (#194, fixes #192):**
  - When a held-back Shift-Line press is cancelled (by switching tools or canvases, changing a setting, closing the canvas, or drawing on a locked or hidden layer), pen drags are swallowed until pen lift and pen capture is released cleanly. A Clip Studio Paint `5.2.1.0` stroke-pool guard (`check_brush_stroke_seh`) also ignores drags and lifts arriving with no started stroke from any other cause, turning itself off on other versions; Shift lines are a likely but unproven cause of the observed drawing crash, and the broken state was reproduced and verified in automated tests only. Fixed `MiniDumpExceptionInfoPod` 4-byte packing and file access so crash dumps are no longer always 0 bytes, pruned old empty dumps, and moved dump writing onto a helper thread with a 10-second timeout so a crash cannot freeze Clip Studio Paint.
- **Time-Travel History per-drawing identity and reload hand-over (#195, fixes #193):**
  - Keeps each drawing's Time-Travel History bound to its own name, file path, and contents across multiple open drawings by pairing active document ID and path atomically (`ActiveDocument`), refusing mismatched paths or foreign named checkpoints, tying crash rescue to the on-screen drawing, and continuing history cleanly across Save As. Repairs existing mislabeled rows once per startup in the background (1.5 s budget), showing unconfirmed rows as `"Unknown drawing"` until opened again while still offering recovery. Drains outgoing-generation history tasks and hands remaining queued work (with automatic worker restart) across updates without losing pending commits.
- **Time-Travel Recovery layer structure, monochrome layers, and ruler crash fixes (#185, fixes #184):**
  - Records and restores full layer-tree metadata (`CTLT` v1: names, folders, z-order, visibility, opacity, blend modes, masks, offsets, and active layer) with live layer resize merging and deleted-mask cleanup, while keeping Gen-0 `BgTask` hot-reload compatibility. Fixes snapshot restore failures caused by duplicate `MainId` collisions and 1-bit monochrome layers (emitting exact 1-bit full-resolution headers and 8-bit grayscale lower mipmaps), and fixes a crash when dragging a perspective ruler onto a recovered layer by writing SQL `NULL` for absent optional `PropBag` columns via whitelisted inserts instead of cloning template rows. Automatically repairs older recovered `.clip` files, reports degraded fallbacks honestly while keeping the original crash backup, avoids file-lock collisions on re-restore, and strengthens the startup crash-loop guard against fast-fail crashes.
- **Brief canvas flashes while drawing, panning, zooming, rotating, or toggling panels (#183, fixes #182; #188):**
  - Validates warm GPU swapchains across canvas edits, tracks tile writes across all mipmap levels with fail-safe eviction watermarks, defers overlay resizes until after the new frame presents, and cancels cel-scrub bursts when starting a brush stroke. Defers mid-paint settle redraws, keeps the GPU overlay mounted when canvas bounds change or when a stale pre-gesture CPU buffer is detected, and paints the current CPU picture behind the overlay before returning to CPU on settle, Stock Mode, or GPU-to-CPU switches (#188). Also fixes a crash in the 16-point flicker diagnostic probe caused by an undersized `TileAcc` stack buffer and adds a static build check (`>= 0x180` bytes).
- **Actions+ recording, undo, step names, and tool setting playback (#190, fixes #189):**
  - Fixes undo/edit notice handling so new edits no longer erase prior recorded steps, `Ctrl+Z` and `Ctrl+Y` remove or restore the exact step, brush strokes leave recorded steps intact, and a single command records as one step without its side effects. Captures modifier-shortcut tool switches, Clip Studio Paint palette auto actions (`AutoActionMgr::RunAutoAction`), manual Actions+ runs, and changes made right before commands, Stop, Stock Mode, or reload, with readable names for commands outside the menu bar, dual-brush and standard tool settings, tool groups, and all blend modes. Fixes mismatched playback property IDs for eight tool settings (`tool.opacity`, `tool.anti_alias`, `tool.blend`, `tool.stabilization`, `tool.density`, `tool.hardness`, `tool.color_mixing`, and `tool.post_correction`) while keeping raw `tool.prop.<id>` scripts unchanged.
- **GPU compositing, 3D cache, hot-reload, and native UI lifecycle hardening (#187, #188):**
  - Fixes GPU rendering of layers clipped to hidden or empty bases and folders with effects (#188), adds Passthrough folder boundary cache keys with bitwise `-0.0f` hash canonicalization, invalidates GPU mipmaps on failed or non-mip passes, and skips misaligned translated 3D cache tiles crossing 256 px boundaries. Adds `CspTurboHotPreflight` ABI checks and rollback on hot-reload failure, keeps Stock Mode callbacks and the Reload button working after reload, and guards concurrent async INI saves. Clears saved native-palette references on view destruction, preserves `WM_QUIT` and cleans up window classes in native modal dialogs, and falls back to stock on failed brush-merge tile locks.
- **Privacy redaction, installer safety, Actions+ file protection, Smart Fill, and worker shutdown (#186):**
  - Tightens bug-report path redaction to an exact allow-list so private files or folders starting with `csp_` or `CLIPStudio` are redacted, and resets installer user-data removal consent on folder change while rejecting unknown elevated operations. Protects Actions+ libraries from being overwritten with starter templates when unreadable or locked (saving a backup instead), writes updates atomically via `ReplaceFileW`, rejects saves above 512 actions without silent truncation, guards expression modulo overflow, and unsubclasses Studio edit boxes on close. Catches out-of-memory exceptions in Smart Fill's background analysis callback and eliminates shutdown deadlocks across all three worker pools via a sequential-consistency handshake.

### Verification
- `csp_turbo_tests.exe --no-bench`: `ALL TESTS PASSED BIT-EXACT!`; `--crash-hardening` and `--history-identity`: all passed.
- `installer_core_tests.exe`: `48/48` C++ installer tests passed (`failed=0`); `CSP-Turbo-Setup.exe --self-test`: all checks passed (`failures=0`); `test_pack_installer_payload.py`: `13/13` packer tests passed.
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check --quiet`: `181/181` 5.2.1.0 hooks, shader SHA-256 verification, release docs, static guardrails, OS-only imports, PE/AV hygiene, and isolated 1-file `LoadLibrary` smoke test passed (`result=0`).
- Live in Clip Studio Paint `5.2.1.0`: normal strokes and seven Shift lines drew as usual and the new stroke check blocked none (#194); with two drawings open, both histories kept their own names (#195); brush opacity dynamics with tilt and velocity and the light table layer color recorded and played back (#191); the GPU / CPU switch applied without a restart (#188). The drawing crash itself was reproduced in automated tests only.

## [1.0.6] - 2026-12-16

Hotfix release for Clip Studio Paint `5.2.1.0` (Windows x64) eliminating remaining multi-monitor / compositor settle flicker and target/swapchain churn across pan, zoom, and cel-flip navigation.

### Fixes and reliability
- **Multi-monitor compositor settle & target churn fix (#181, fixes #180):**
  - Kept per-window `IDCompositionTarget` compositor bindings persistent across idle unmounts and parked `PlaybackLease` swapchains warm between pan, zoom, and cel-flip settles so rapid navigation avoids recreating compositor targets and swapchains dozens of times per minute, and flushed D3D11 GPU commands before exposing newly mounted visuals.
  - Replaced single-VBlank blocking teardown with a non-blocking two-compositor-frame settle latch (`SettleLatchGate`) aware of the canvas monitor's own refresh period on mixed-Hz multi-monitor setups, added `COMPLEXREGION` clip-region coverage checks (`is_clip_region_covering_rect`) to reject update regions with interior cutouts, and extended the pan/zoom settle grace window cleanly (`350 ms`).
  - Deferred GPU Timeline handoff completion out of `WM_PAINT` until after `EndPaint`, `GdiFlush`, and the two-frame latch complete cleanly, and added epoch updates on Timeline hole-blits.
  - Aligned transparent checkerboard square phase on scoped GPU overlays with Clip Studio Paint's window origin across mount and settle boundaries.

### Verification
- `csp_turbo_tests.exe --no-bench`: `ALL TESTS PASSED BIT-EXACT!` (including `--cel-flip-flicker` `F1–F15` and the 8-subsystem deterministic fuzz suite across 235 INI keys with 0 failures).
- `installer_core_tests.exe`: `48/48` C++ installer tests passed (`failed=0`); `CSP-Turbo-Setup.exe --self-test`: `19/19` checks passed (`failures=0`); `test_pack_installer_payload.py`: `13/13` packer tests passed.
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check --quiet`: `180/180` 5.2.1.0 hooks, shader SHA-256 verification, release docs, static guardrails, OS-only imports, PE/AV hygiene, and isolated 1-file `LoadLibrary` smoke test passed (`result=0`).

## [1.0.5] - 2026-12-16

Hotfix release for Clip Studio Paint `5.2.1.0` (Windows x64) fixing cel-flipping flicker and Light Table / overlay scrubbing delays, alongside crash resilience, per-engine circuit breakers, and guaranteed file recovery hardening.

### Fixes and reliability
- **Cel-flipping flicker and fallback settle delay fix (#179, fixes #178):**
  - Eliminated stale-frame flicker when stepping between animation cels via keyboard shortcuts or scrubbing by keeping accelerated playback synced with Clip Studio Paint's active-cel visibility changes and preventing stale pre-plans or duplicate hover repaints from holding the prior cel on screen.
  - Preserved active accelerated frames and overlays across multi-pass partial redraws, added target-monitor VBlank synchronization on secondary displays running at different refresh rates, routed overlay detaches through Clip Studio Paint's native canvas invalidation so toggling Turbo off refreshes immediately, and intersected settled blits against the active GDI clip region.
  - Fixed a fallback settle deadlock when flipping onto cels with Light Table, onion skin, or other CPU-rendered view modes so CPU fallback settles complete in a single pass instead of looping redraws until the fallback timeout, and prevented synchronous fallback redraws from stalling key presses.
- **Crash resilience, per-engine circuit breakers, and guaranteed file recovery (#177):**
  - Added cross-generation `CrashShield` per-engine circuit breakers (21 isolated engine slots), `FatalCrashLatch`, VEH-assisted UEF protection, stack overflow guard headroom, atomic hook rollback, and exception-safe UI window procedures (`T1–T8` and `C1–C6` crash hardening suite).
  - Guaranteed Time-Travel crash recovery with allocation-free emergency `.ctem` tile sidecar flushes, CRC32-verified next-boot ingestion, deferred save verification, and non-destructive best-effort snapshot reconstruction.

### Documentation
- Updated `README.md` with the 4K keyframed pre-render, multi-core layer blending, viewport downsampling, and live GPU playback performance metrics tables.

### Verification
- `csp_turbo_tests.exe --no-bench`: `ALL TESTS PASSED BIT-EXACT!` (including `--cel-flip-flicker` `F1–F9`, `--crash-hardening` `T1–T8` + `C1–C6`, and the 8-subsystem deterministic fuzz suite across 235 INI keys with 0 failures).
- `installer_core_tests.exe`: `48/48` C++ installer tests passed (`failed=0`); `CSP-Turbo-Setup.exe --self-test`: `19/19` checks passed (`failures=0`); `test_pack_installer_payload.py`: `13/13` packer tests passed.
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check`: `180/180` 5.2.1.0 hooks, shader SHA-256 verification, release docs, static guardrails, OS-only imports, PE metadata, installer PE hygiene, and isolated 1-file `LoadLibrary` smoke test passed (`result=0`).

## [1.0.4] - 2026-12-15

Workspace and tool usability release for Clip Studio Paint `5.2.1.0` (Windows x64): disable Alt menu row activation, Hold Space + drag scrolling across CSP-Turbo panels and popups, free-draw Smart Fill gap dam lines, reliable double-tap dock header collapsing across left, right, bottom, and semi-collapsed docks with a configurable collapse target, Actions+ Light Table layer selection fix, and panel tab and side-by-side split stability fixes.

### Drawing tools, workspace, and Actions+
- **Disable Alt menu row activation (experimental, #163):** Tapping or releasing `Alt` (for example after the Alt eyedropper, an Alt+drag brush resize, or an Alt+click) no longer activates Clip Studio Paint's top menu bar (`File`, `Edit`, and so on) or traps keyboard focus in menu mode, while keeping Alt shortcuts, `Alt+F4`, `Alt+Space`, `F10`, and clicking the menu bar working normally. Configurable under **Window -> CSP Turbo -> General -> Hotkeys**.
- **Hold Space + drag scrolling in CSP-Turbo panels (#164):** Hold `Space` and drag with mouse or pen to scroll CSP-Turbo panels and dropdown popups (**Window -> CSP Turbo**, **Preferences -> Turbo**, **Actions+ Studio**, **My Actions+**, **Time-Travel History**, and **Redo Recovery**) without accidentally toggling controls or interfering with text inputs, shortcut capture, or `Ctrl`/`Shift`/`Alt` + `Space`.
- **Smart Fill free-draw gap dam lines (experimental, #166):** `Shift+drag` now draws a curved centerline gap dam following your mouse, Wintab, or Windows Ink stroke with Far-Side Flip support and automatic straight-line fallback for near-straight strokes. Turn off **Free-draw dam lines** under **Tools -> Smart Fill** to use straight dams.
- **Double-Tap Header Bar to Collapse Dock fixes and Collapse to option (#170, #172, #174, #176, fixes #169, #171, #173, #175):**
  - Fixed main-frame window filtering so docked headers on left, right, and bottom palettes respond reliably to mouse, Wintab stylus, and Windows Ink, and added bottom-dock horizontal tab bar (`PWBoothTabBar`, such as Timeline) support.
  - Fixed immediate post-collapse and post-restore double-click re-arming so back-to-back collapse and expand cycles work on the first double-click.
  - Fixed semi-collapsed (icon-strip) side and bottom headers by removing extra button padding on compact state-2 bars, tolerating slight second-tap drift once Tap 1 lands on the bar (while keeping direct button clicks stock), enabling double-click along the empty vertical icon strip below palette icons on side columns at all DPIs, scanning the main shell dock tree so columns with open flyouts stay active, and reconciling mid-pair touch toggles.
  - Added the **Collapse to** dropdown under **Window -> CSP Turbo -> General -> Double-Tap Header Bar to Collapse Dock** (`double_tap_header_collapse_mode`) to choose **Fully collapsed (thin bar)** or **Semi-collapsed (icon strip)**.
- **Actions+ Find & select layer on Light Table layers (#168, fixes #167):** Fixed Actions+ layer selection doing nothing when a Light Table proxy layer is currently selected.
- **CSP Turbo settings tabs and side-by-side split protection (#165):** Fixed missing **Tools / Performance / General** tabs in **Window -> CSP Turbo** across resizes and toggles, and protected saved side-by-side dock splits from being lost across Stock Mode toggles and reloads.

### Documentation
- Clarified in `README.md` that CSP-Turbo never writes to or modifies `.clip` project files and affects only the running Clip Studio Paint application and its renderer.

### Verification
- `csp_turbo_tests.exe --no-bench`: `ALL TESTS PASSED BIT-EXACT!` (including `--alt-menu`, `--smart-fill-freehand`, `--header-collapse` T1-T10 + T1g, `--lt-select`, and the 8-subsystem deterministic fuzz suite across 235 INI keys with 0 failures).
- `installer_core_tests.exe`: `48/48` C++ installer tests passed; `CSP-Turbo-Setup.exe --self-test`: `19/19` checks passed (`failures=0`); `test_pack_installer_payload.py`: `13/13` packer tests passed.
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check`: `180/180` 5.2.1.0 hooks, shader SHA-256 verification, release docs, static guardrails, OS-only imports, PE metadata, installer PE hygiene, and isolated 1-file `LoadLibrary` smoke test passed (`result=0`).

## [1.0.3] - 2026-12-15

Full GPU animation playback and interactive GPU canvas compositing, GPU Timeline rendering, exact GPU area-box viewport filtering, standalone 1-click GUI installer, one-click privacy-redacted Bug Reports & Logs saver, Dim Eye on Empty Layers, Shift-Line angle snapping, wider double-tap rotation reset, double-tap dock header collapse, per-tab timeline view memory, and comprehensive stability hardening for Clip Studio Paint `5.2.1.0` (Windows x64).

### Full GPU Playback and interactive GPU canvas
- **Full GPU Playback and interactive GPU compositor (#73, #75, #76, #77, #78, #81, #83, #84, #88, #89, #91, #94, #141):** Composites eligible animation frames and pan/zoom/rotate/scrub frames directly on Direct3D 11 (`Texture2DArray` sparse tile pool, single-dispatch compute compositor, lock-free multi-threaded tile planner, same-frame reuse, and async pre-planning), supporting all 30 integer blend modes, depth-64 folder nesting, masks, clip-to-below groups, canvas-capped VRAM headroom, and automatic idle VRAM reclaim.
- **Broad layer-type and effect coverage (#96, #100, #106, #109, #110, #114, #119, #120, #122, #125):** Adds GPU support for 8-bit alpha-only and 1-bit monochrome layers and masks, Layer Color and Expression Color colorization, 1D/luma tonal correction layers, 3D tetrahedral LUTs (Hue/Saturation, Color Balance, Channel Mixer) and Color Profile Proofing, ProxyFx leaf layer effects (Border, Watercolor, Tone, Extract Line), Gradient and Image Material layers, 3D/Vector/Text lazy materialization with playback materialize-ahead, and projective/perspective keyframe transforms.
- **Pose-keyed 3D VRAM cache and canonical-space 3D pan cache (#152, #153, #157):** Caches rendered 3D poses directly in GPU VRAM with whole-pose eviction, pre-commit admission, and duplicate-paint elimination; renders static 3D layers inside translating Animation Folders once in film-plane space and updates only newly exposed strips via phase-locked camera transform alignment (`Cam3DExtract2DSimilarity`) with automatic phase-class fallback and overlap audits, eliminating repeated full-canvas 3D OpenGL renders on loop playback and unlocking smooth 24 FPS playback on multi-layer 3D animations. Also fixes Fast 3D RAM cache zero-hit key drift, expands GPU prefix-memo headroom, and extends mild-pressure idle GPU VRAM retention to 20 seconds.
- **Exact GPU area-box viewport filtering and overlay parity (#145, #154):** Replaces hardware trilinear, plain bilinear, and point sampling during GPU pan, zoom, and rotate with an analytic separable area-box filter matching Clip Studio Paint's settled high-quality display across all zoom levels and rotation angles, aligns GPU overlay guide lines to Clip Studio Paint's exact integer-floor pixel positions with single-pass collinear border blending, ensures deferred tile uploads converge cleanly after rapid pans, and keeps 3D and composite caches alive during Space-held navigation.
- **GPU playback CPU-bottleneck elimination, VRAM sizing, and 3D cache fixes (#160):** Exempts dedicated-VRAM-resident GPU textures from Clip Studio Paint's private-memory check (`QuerySystemAndProcessMemory`, tapered cleanly to zero whenever free system RAM gets low and bypassed in Stock Mode) so automatic GPU VRAM budgeting safely scales up to 3 GB on 12 GB+ GPUs without triggering disk swaps; batches tile uploads through reusable mapped GPU staging buffers with content-hash skipping for unchanged 3D tiles and non-blocking D3D11 GPU execution timestamp queries; recycles single-use animated resample outputs without exhausting memo space or splitting frames; fixes false-positive flat/transparent overlap lockouts and post-render LOD-0 probing in the canonical 3D cache; separates 3D pose and canonical caps with frozen-pose protection and automatic unfreeze; and aligns delayed GPU Timeline refreshes into inter-frame gaps under external 60 Hz frame limiters.
- **Readable playback FPS/mode/ms readout, VRAM headroom, and visual parity fixes (#112, #127, #128, #129, #131, #133, #134, #137, #139, #140, #144, #146, #149, #158, #161, #162):** Redesigns the live render mode, frame time, and FPS readout beside Clip Studio Paint's playback FPS counter into a crisp, high-contrast solid pill matching dark and light themes with explicit `VRAM N MB` labeling, color-coded `3D`, `VRAM`, `Proof`, and `LOD` keywords, right-anchored fixed-width columns, smoothed updates, semantic mode accent bar, and matching GPU/CPU drawing paths; preserves full GPU tile-pool VRAM headroom on Play start and under memory pressure, enables immediate LZ4 compression in the 3D tile cache under memory pressure with 256 px tile alignment, eliminates one-frame stale lag during fast timeline scrubbing, fixes blank playback FPS readouts and per-frame multi-solid flat-color tile preservation, eliminates layer flicker, brush/ruler overlay disappearance, scrub preview scaling bugs, cold-open 3D lazy stalls, and monitor refresh-rate pacing issues, and fixes panning during active GPU playback.

### GPU Timeline and animation workflow
- **Shared DirectComposition host, GPU Timeline, and rapid scrubbing hardening (#121, #123, #124, #128, #130, #142, #156):** Hosts Canvas and Timeline layers independently on a shared DirectComposition compositor for instant Timeline scrubbing, playback, horizontal/vertical panning, continuous zoom, and Temp Loop bracket dragging with automatic pixel-parity checking, immediate unmount when palettes are hidden, and no spurious wakeups on tab switch or hover. Eliminates left-margin negative-scroll and pan-reversal overscan rebuild storms, coordinates Canvas and Timeline GPU presents under external frame limiters so Canvas frames retain priority without UI stalls, and gates scrub LOD to active fast motion with automatic full-resolution refinement on pause or release.
- **Remember timeline view between tabs (#136):** Saves and restores each file tab's timeline scroll position and zoom level automatically when switching tabs.
- **Per-document Temp Loop scoping and streamlined ruler (#85, #132):** Keeps Temporary Timeline Loop Points scoped per document/timeline across file tabs and removes the legacy Loop Range dropdown and pill-over-header options.

### Drawing tools, layer palette, and workspace
- **Dim Eye on Empty Layers (#97, #105):** Dims the Layer palette eye icon on empty raster layers and folders containing only empty layers using Clip Studio Paint's native dimmed-eye style, updating immediately after strokes and erasures.
- **Shift-Line angle snap and pressure fixes (#98, #103, #104, #108):** Adds configurable modifier-held angle snapping (`Shift+Ctrl` by default, or `Shift+Alt`, 1° to 90° steps) with snapped straight-line preview guides, resolves tool modifier bindings cleanly via Clip Studio Paint's tool manager, and preserves initial-point thickness across undo and redo.
- **Wider double-tap to reset rotation (#147):** Adds a stylus- and mouse-friendly configurable double-tap radius (default `36 px`, `8` to `120 px` in **Performance -> Canvas and viewport**) and `400 ms` press-to-press window while rotating with `R` or `Shift+Space`, with drag-slop cancellation so rotation drags never falsely reset.
- **Double-Tap Header Bar to Collapse Dock (#148):** Adds double-tapping left, right, or bottom dock header bars (and collapsed side strips) with mouse, Wintab stylus, or Windows Ink to collapse or expand docks via Clip Studio Paint's native chevron actions, without interfering with dock dragging or floating panels.
- **Side-by-side panel docking hardening (#116, #126, #135, #142):** Prevents workspace resets on load, fixes oversized collapsed bottom split panels, honors Clip Studio Paint's **Fix width/height of palette dock** on split dividers, respects Stock Mode on startup, and preserves saved splits across disabled saves and exits.

### Standalone 1-click installer, core performance, and stability
- **Standalone 1-click GUI installer (`CSP-Turbo-Setup.exe`, #70, #143):** Compresses `CSP-Turbo.dll` with native Windows LZMS, auto-detects Clip Studio Paint, verifies SHA-256, unblocks the DLL, registers an Installed Apps entry, prevents stale or dev DLL packaging, respects `--keep-disabled` across UAC elevation, and cleanly removes user data on both Program Files and writable installs.
- **One-click Bug Reports & Logs saver (#159):** Adds **Window -> CSP Turbo -> General -> Bug Reports & Logs** (experimental) with selectable time frames (**Last 1 minute**, **Last 5 minutes**, **Last 15 minutes**, **Last 1 hour**, and **Entire session**), **Save log...** via native COM Save As dialog, **Open folder**, an in-memory event and 10-second telemetry recorder active in release builds without disk logging, and fail-closed privacy redaction that removes usernames, local paths, and artwork filenames before saving a plain `.txt` report for GitHub issues.
- **Core performance, Redo Recovery, and fuzz-hardened stability (#72, #74, #79, #87, #95, #118, #138, #142, #151, #155):** Lifts the CPU compositor to depth-64 folders and all 30 blend modes, trims RAM/VRAM/thread/handle/idle-CPU footprint, fixes slow `.clip` saves and cache memory flapping, bypasses the composite cache on active Light Table views, fixes Smart Fill underflow and Tool Property message ID collisions, eliminates multi-second UI freezes during undo/save/lock contention, removes the brief Current Canvas flash during Redo Recovery branch preview switches, makes Redo Recovery branch swaps transactional so undo history is protected under allocation failure, strips stray NUL bytes from config files and preserves UTF-8 non-ASCII history paths, hardens legacy center-dock Command Bar sanitization and integer bounds, adds a deterministic seeded fuzz suite covering eight core subsystems, and hardens exit teardown, GPU driver-reset recovery, UI-thread cache reloads, and overlay clear safety.

### Verification
- `csp_turbo_tests.exe`: `ALL TESTS PASSED BIT-EXACT!` (including `--fps-hud`, `--bug-report-log`, `--gpu-cpu-opt`, 43 canonical 3D and pose hygiene test groups, and `--fuzz-heavy`).
- `installer_core_tests.exe`: `48/48` C++ installer tests passed; `test_pack_installer_payload.py`: `13/13` packer tests passed.
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --installer .\bin\CSP-Turbo-Setup.exe --isolated --release-check`: `178/178` 5.2.1.0 hooks, shader SHA-256 verification, release docs, static guardrails, OS-only imports, PE metadata, installer PE hygiene, and isolated single-file `LoadLibrary` smoke test passed.

## [1.0.2] - 2026-12-12

Smart Fill drag-to-fill and centerline gap dams, Shift-Line peak endpoint pressure, nested panel docking, full-canvas recovery thumbnails, AVX2 viewport downscaling, and Windows Defender false-positive hardening for Clip Studio Paint `5.2.1.0` (Windows x64).

### Smart Fill and interactive gap fixing
- **Exact centerline virtual gap dams (#67, fixes #66):** Virtual gap dams (clicked leak rings, drag-selected pins, fallback wide seals, manual `Shift+drag` dams, and `Shift+click` Far-Side Flips) now place their watertight wall strictly on the far side and clip fill with subpixel precision along the exact center of the line across both `Below` and `SameLayer` modes instead of stopping 1.5 to 3+ pixels short on the near side.
- **Drag-to-fill restoration, multi-pocket gap suggestions, and lossless retro-unfill (#60, #63, #65, fixes #57, #58, #62, #64):** Restores native Clip Studio Paint drag-to-fill across multiple pockets, removes hover/select cursor and button flicker, enables gap suggestions and single-Undo retro-unfill after drag-to-fill strokes, suppresses closed-pocket decoy pins during border leaks, and hardens pinhole-seal upgrades.
- **Multi-gap drag-select and `Ctrl+Shift` Quick Unfill (#31):** Click and drag across multiple red gap pins to close them in a single action; hold `Ctrl+Shift` and click with the Fill tool to quick-unfill with Transparent or Secondary color (configurable in **Tools -> Smart Fill**).
- **Gap Fill Suggestions toggle and multi-hop downstream suggestions (#56):** Adds a toggle in **Tools -> Smart Fill** to turn off gap suggestion buttons, and detects downstream gaps past the initial leak opening or opened pinches.
- **Enclosed-space and gap detection accuracy (#35, #53):** Eliminates false dust-speck gap pins, improves wide and soft-wall gap recognition, and fixes enclosed-space leaks across opaque, textured, and gap-pin paths.

### Drawing tools and workspace
- **Shift-Line peak second-point pressure (#49, #51, #61, fixes #48, #50, #59):** Defers Shift-line endpoint commit until pen lift so the end of a Shift-constrained straight line captures peak stylus pressure instead of thin pen-down pressure, including right after normal brush strokes and with stabilizer active.
- **Recursive nested side-by-side panel docking and bottom-panel splits (#29):** Supports further dividing already-split docked panels and vertically dividing bottom docked panels with draggable resize dividers.
- **Brush Size Lock fixes (#14, #23):** Shows the padlock reliably on brushes with expandable Brush Size rows and keeps the padlock in the same consistent position to the right of the slider across all brushes.

### Time-Travel Backup and Recovery
- **Two-tier full-canvas recovery thumbnails (#55):** Fixes missing, partial, and seamed recovery thumbnails in **Window -> Time-Travel History**.
- **Newly created layer WAL journaling (#37):** Journals newly added unmapped layers in the WAL and synthesizes them cleanly during `.clip` recovery.
- **Zero-copy UI flush and POD layer walk (#16, #27):** Removes UI-thread layer-map deep copies, heap allocations, and per-node SEH from history flushes (`4.4x` faster layer walks).

### Performance, viewport, and reliability
- **AVX2 Viewport Area-Box Downscaler (Engine 70b, #33, #39, #41):** Adds bit-exact AVX2 viewport downscaling (`0x34C6590`), vectorizes rotated 2x2 and 3x3 opaque downscales with 4-wide `vpmaddwd`, and eliminates a 13.5 KB stack frame and `__chkstk`.
- **Post-pan/zoom render slowdown and cache tuning (#20, #25, #47):** Fixes rendering slowdowns after panning/zooming in Engine 81c and memory-pressure management, fixes static brush sub-folder cache misses, and preserves a 32 to 64 MB slab-aware `VirtualTileSlabPool` floor under heavy slab load.
- **UI and log hygiene (#43, #45):** Eliminates `GetClassNameW` syscall storms in `PreTranslateMessage` and caps append-only diagnostic and Actions+ logs with 512 KB atomic `.prev` rotation.
- **Windows Defender false-positive hardening and host gate (#15, #18):** Strips dev-only profiler and subprocess APIs from release builds, locks hook trampolines to `PAGE_EXECUTE_READ` (W^X), embeds Windows `VS_VERSION_INFO` and PE checksum, and strictly gates session startup to `CLIPStudioPaint.exe`.

### Verification
- `csp_turbo_tests.exe`: `ALL TESTS PASSED BIT-EXACT!`
- `verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --isolated --release-check`: `166/166` 5.2.1.0 hooks, release docs, static guardrails, OS-only imports, PE metadata, and isolated single-file `LoadLibrary` smoke test passed.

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
