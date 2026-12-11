# Clip Studio Paint Version Migration Playbook (`CSP-Turbo`)

Permanent engineering reference documenting every ABI, struct layout, RVA shift, and failure-mode discovery from migrating `CSP-Turbo` from Clip Studio Paint **`5.1.5.0`** to **`5.2.1.0`**. Use this playbook whenever a new Clip Studio Paint update ships so future migrations go smoothly and safely.

---

## 1. Version Profiles & Reference Snapshots

| Version | File/Prod Version | PE TimeDateStamp | `SizeOfImage` | File Size | `.pdata` Funcs | Host SHA-256 | Reference File |
|---|---|---|---|---|---|---|---|
| `csp-5.1.5` | `5.1.5.0` | `0x6AA92D65` | `0x05CC5000` | `93,654,488 B` | `185,990` | `6a80a8ff77f1b58cfbab73af6b7b3319706e0a6cbbbc44e87f09845ff5a31946` | `profiles/csp_5.1.5.0_ref.json` |
| `csp-5.2.1` | `5.2.1.0` | `0x6B0FC145` | `0x06750000` | `105,501,080 B` | `215,735` | `7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7` | `profiles/csp_5.2.1.0_hooks_verified.json` |

### Permanent Safety Infrastructure (`v3.5.56+`)
- **Version Guard & Crash Tracer:** `cpp/csp_turbo/src/version_and_trace.hpp` checks `VS_FIXEDFILEINFO`, PE timestamp, `SizeOfImage`, and CNG SHA-256 on startup. Unknown CSP versions automatically drop into **safe stock passthrough**, write `pending_csp_update.json`, and log to `csp_turbo_version_trace.log`.
- **Per-Hook Tracing:** Every `InlineHookX64::install` logs expected vs actual prologue bytes and cleanly skips `rva == 0ULL` deferred hooks.
- **Boot Crash-Loop Guard:** If a crash occurs inside `CSP-Turbo-Core.dll` within 15 seconds of startup, the next launch automatically skips hooks once and logs full registers + 24-frame stack trace to `tmp/csp_turbo_crash_trace.log`.
- **INI `[migration]` Section:** `allow_unknown_version=0`, `trace_verbose=1`, `enable_crash_tracer=1`, `crash_loop_guard=1`, `skip_rvas=` (mirrored in both `csp_turbo.ini` and `bin/csp_turbo.ini`).

---

## 2. Critical Binary & Struct Layout Discoveries (`5.1.5.0 -> 5.2.1.0`)

### A. `PWLayer` Struct `+8` Byte Shift (CRITICAL!)
Everything at `+0x00 .. +0x1B8` stayed **identical** (`+0x68` ext-prop RB-tree, `+0x98` mask, `+0xB8` mipmap, `+0x130` name `PWString`, `+0x160` ltype, `+0x16C` flag, `+0x170` selected, `+0x174` lock bits, `+0x178` clip, `+0x1A4` blend mode, `+0x1A8/+0x1AF/+0x1B3/+0x1B7` palette color).

**Everything from `+0x1BC` onward shifted by `+8` bytes in `5.2.1.0`:**

| Field | `5.1.5.0` Offset | `5.2.1.0` Offset | Files Affected |
|---|---|---|---|
| `folder_flags` (`uint32_t`) | `+0x1BC` | **`+0x1C4`** | `auto_tool_switch.hpp`, `dllmain.cpp`, `test_and_bench.cpp` |
| `PWLayer` `parent` `weak_ptr` (`px`, `pn`) | `+0x1C0`, `+0x1C8` | **`+0x1C8`, `+0x1D0`** | `auto_tool_switch.hpp`, `expanded_auto_actions.hpp`, `file_load_turbo.hpp` (Engine 35a), `running_file_history.hpp`, `paste_folder_turbo.hpp`, `ui_turbo_engines.hpp`, `test_and_bench.cpp` |
| `children` `std::vector<shared_ptr>` (`beg`, `end`) | `+0x1E0`, `+0x1E8` | **`+0x1E8`, `+0x1F0`** | `running_file_history.hpp`, `paste_folder_turbo.hpp`, `ui_turbo_engines.hpp`, `expanded_auto_actions.hpp`, `test_and_bench.cpp` |
| `UUID` (16 bytes: `lo`, `hi`) | `+0x1F8`, `+0x200` | **`+0x200`, `+0x208`** | `auto_tool_switch.hpp`, `expanded_auto_actions.hpp`, `running_file_history.hpp` |

**How to verify `PWLayer` offsets on future CSP versions:**
1. Disassemble `IsDescendantLayer` (checks `parent` `weak_ptr` and `children` vector) and `HasAncestorFlag16C` (walks `parent` `weak_ptr`).
2. Disassemble `PWLayerManager::SetCurrentLayer` / `classify_pw_layer_kind` callers to confirm `folder_flags` and `UUID`.

### B. Non-Linear Code Insertion Jump (~`+7 MB` Around `0x3A00000`)
- Between `0x00100000` and `0x03550000`, `.text` shifts are relatively gentle (`+0x20K .. +0xA0K`).
- Around `0x03A00000`, CSP `5.2.1.0` inserted ~7 MB of new code, causing late `.text` classes to jump by `+0x6CAK .. +0x71CK`:
  - `PWDBSQLiteChunk::Close`: `0x3B476C0 -> 0x4263940` (`+0x71C280`)
  - `PWDBSQLiteChunk::Open`: `0x3B47B10 -> 0x4263D90` (`+0x71C280`)
  - `PWDBSQLiteChunk::ReadChunkSlot`: `0x3B4B060 -> 0x42672F0` (`+0x71C290`)
  - `PWDBSQLiteChunk::ExecChunkSqlRw`: `0x3B4E010 -> 0x426AB70` (`+0x71CB60`)
  - `PWLegacyUXWindowSurfaceImpl::Draw`: `0x40B9A90 -> 0x4783DE0` (`+0x6CA350`)
  - `PWLegacyUXWindowSurfaceImpl::dtor`: `0x40BA560 -> 0x4784AE0` (`+0x6CA580`)
- **Lesson for migration scripts:** Never assume a uniform monotonic window across the entire binary; use Pass-1 anchors + RTTI/string/IAT xrefs + `.pdata` function size filtering (`scripts/verify_and_locate_521.py`, `scripts/locate_521_by_rtti_and_iat.py`).

### C. Key Non-Hooked Direct Calls, Singletons, Vtables & IAT Slots (`5.2.1.0`)

| Symbol / Role | `5.1.5.0` RVA | `5.2.1.0` RVA | Notes |
|---|---|---|---|
| `PWApplicationColor` (Theme singleton) | `0x556A7E0` | **`0x5F81568`** | `csp_theme.hpp` |
| `PWView` base vtable | `0x4580B08` | **`0x4CC59B0`** | `turbo_features_panel.hpp` |
| `PWCanvasModel` vtable | `0x460BC40` | **`0x4D4E408`** | `running_file_history.hpp` |
| `PWZLibSwapCompressor` vtable | `0x4644400` | **`0x4D86B30`** | `Compress=0x34F02C0`, `Decompress=0x34F0350` |
| `URApp::ApplyWorkspace` (registers `Window -> CSP Turbo`) | `0x317920` | **`0x33D440`** | `19B` prologue (`sub rsp, 310h`), checks `[rcx+0x530]` |
| `URApp` `menu_mgr` `shared_ptr` (`ptr`, `ctrl`) | `+0xC18 / +0xC20` | **`+0xC08 / +0xC10`** | **Shifted `-0x10`!** Verified via `SetMenuMgr` caller @ `0x3DB79D` (`turbo_features_panel.hpp`) |
| `PWString::PWString(const char*)` (2-arg ASCII ctor) | `0x20EADA0` | **`0x2181C80`** | **Caution:** `0x2181E00` is the 3-arg `(char*, int len)` overload — calling it with 2 args crashes! |
| `DockWindowManager::RegisterPalette` (18-arg) | `0x1BC08E0` | **`0x1C4C930`** | Verified via `0x2BA4C5` (`lea rcx, [r13+0x528]`); `PWView` vtable slots `[1],[8],[42],[78]` unchanged |
| `PWTimeLinePlayer` temp-loop range fields | `+0x38 / +0x40 / +0x48` | **`+0xE0 / +0xE8 / +0xF0`** | `use_range` (`u8`), `range_start` (`f64`), `range_end` (`f64`); `PWTimeLine*` @ `+0xD0` (`OnTimerTick @ 0x30EFE20`) |
| `Feature 10` (`PWTimeControllBarView::Draw`, `PWTimeLineLayoutView::Draw`, `GetEndFrame`, `g_loop_play`) | `0x2FA4260 / 0x2D553D0 / 0x372D430 / 0x51C456C` | **`0x302B820` / `0x2E05500` / `0x37BEF00` / `0x5B829FC`** | Slot `[45]` on both RTTI vtables (`0x4D63430` / `0x4D598E0`); ruler `+0x248/+0x260/+0x268` & model `+0x58 -> +0xB0` unchanged |
| `ShowWindowInner` tail target (`g_fn_show_window_tail`) | `0x1B4F...` | **`0x1B6F1B0`** | Verify via `jmp` at `ShowWindowInner + 0x55` (`0x1B7109A`)! |
| `PWToolManager` 5-call sub-tool API | `0x2A83390 / ...` | **`0x2B11380` / `0x2050910` / `0x2AFB950` / `0x0B81450` / `0x2B210C0`** | Verified against shortcut switcher @ `0x82027E` |
| `PWActionController` / `URActionController` vtables | — | **`0x4D51CC8` / `0x4B5CDE0`** | Auto-Action controller RTTI for Wave 3 |
| `IAT: StretchDIBits` (`gdi32.dll`) | `0x43EC490` | **`0x4B0A4E8`** | `dllmain.cpp` |
| `IAT: SelectClipRgn` (`gdi32.dll`) | `0x43EC498` | **`0x4B0A4F0`** | `dllmain.cpp` |
| `IAT: SetClassLongPtrW` (`user32.dll`) | `0x43ED808` | **`0x4B0BD78`** | `dllmain.cpp` |
| `IAT: CreateFileW` (`kernel32.dll`) | `0x43EC7C8` | **`0x4B0A850`** | `dllmain.cpp` |
| `TileHandle::Lock` / `Unlock` | `0x340FFE0 / 0x3410040` | **`0x34A1D90` / `0x34A1DF0`** | `running_file_history.hpp`, `dllmain.cpp` |
| `PWOffscreenLock::Seek` (`g_fn_lock_seek`) | `0x33C8780` | **`0x3458F00`** | `dllmain.cpp`, `ui_turbo_engines.hpp`, `canvas_mt_turbo.hpp` |
| `ScopedLock::Unlock` (`g_fn_rw_unlock`) | `0x20F9F10` | **`0x21909A0`** | `dllmain.cpp` |
| `sqlite3_prepare16_v2` / `step` / `finalize` | `0x3468E50 / 0x3469BB0 / 0x346AE20` | **`0x34F4DF0` / `0x34F58B0` / `0x34F67E0`** | `sqlite_turbo.hpp`, `file_load_turbo.hpp` (Engine 34a) |
| `sqlite3_column_int64` / `text` / `bytes` | `0x346A7B0 / 0x346A8A0 / 0x346AB60` | **`0x34F6140` / `0x34F6230` / `0x34F6510`** | `file_load_turbo.hpp` (Engine 34a; `int`=0x34F6050, `text16`=0x34F6330, `blob`=0x34F6430, `bytes16`=0x34F6600) |
| `PWStream::Seek` / `Read` / `ReadBE64` & `PWByteBuf::Resize` | `0x20F87E0 / 0x20F81E0 / 0x20F87B0 / 0x20F74C0` | **`0x218F2C0` / `0x218ECE0` / `0x218F2A0` / `0x218D7F0`** | `file_load_turbo.hpp` (Engine 34a; verified inside `ReadChunkSlot @ 0x42672F0`) |
| `TileEntry::Notify` & `TileEntry::MarkPartialDirty` | `0x20F9F20 / 0x343DB90` | **`0x21909B0` / `0x34D12C0`** | `dllmain.cpp` (Engine 60 `fast_mark_rect_dirty_seh`; verified inside `MarkRectDirty @ 0x344F5C0`) |
| `PWString` inline SSO layout | `+0x08` heap / `+0x18` len / `+0x20` SSO[8] | **UNCHANGED** | Verified via `PWString::Ctor @ 0x2181E00` -> `0x21823E0`; use zero-RVA inline lambdas in `ui_turbo_engines.hpp` & `freeze_killers_v27.hpp`! |
| `PWTimeLine::GetCurrentFrame` / `SetCurrentFrame` | `0x1FEC900 / 0x1FEC9C0` | **`0x2062AF0` / `0x2062BB0`** | 5-byte leaf functions (`F2 0F 10 41 20 C3`) — call directly, never inline-hook! |
| `PWView::ConvertToWindow` (Rect `int32[4]`) | `0x19D08D0` | **`0x19F5010`** | **Twin-Prologue Caution!** `0x19F4A30` (`ConvertPointDoubleToWindow`, `cvtdq2pd`/`addsd`) has an identical 739B prologue; `0x19F5010` calls `0x19F5550` (`movups` 16B rect + `PWRect::Offset`). Wrong twin leaves **CSP Turbo** window blank and hides the **Timeline Temp Loop** button! |
| `PWSash` root-view `weak_ptr<PWWindow>` | `+0x240 / +0x248` | **`+0x240 / +0x248`** | Extracted automatically from `PWSash` RTTI vtable (`0x4CD0EC0`) slot `[88]` (`0x1B7AE60`) |
| `SizeOfImage` upper bound check in `dllmain.cpp` | `0x5800000ULL` | **Dynamic (`g_sym_table.size_of_image()`)** | Zero hardcoding! |

### D. Zero-RVA Inline Getters Pattern (Prevents Future Breakage!)
Many tiny CSP accessor functions (`PWString::Length/Data`, `PWOffscreen::Width/Height/RGBStride/AlphaStride`, `TileAccessor::Offset`) only read 1 struct field. Replacing them with inline `+[](void* p)` lambdas eliminates dozens of fragile RVAs across `turbo_features_panel.hpp`, `ui_turbo_engines.hpp`, `canvas_mt_turbo.hpp`, `anim_preview_turbo.hpp`, and `file_load_turbo.hpp`!

---

## 3. High-Impact Migration Pitfalls Caught & Fixed

1. **Silent SEH Abort from Non-`InlineHookX64` Direct IAT/Memory Writes (`GlStateShadowTurbo::install`):**
   - **Symptom:** `csp_turbo_version_trace.log` showed `SESSION_START ... profile=csp-5.2.1` with **no `SESSION_HOOKS_DONE`**, `csp_turbo_init.log` stopped abruptly right after Feature 4, and neither `Window -> CSP Turbo` nor the `[Turbo]` title tag appeared (no crash dialog because CSP wraps `TriglavPluginCall` in `__try/__except`).
   - **Root Cause:** `GlStateShadowTurbo::install()` wrote directly to hardcoded `5.1.5.0` IAT RVAs (`0x43ED1A0..0x43ED4F8`), which landed inside read-only `.text` in `5.2.1.0` and threw an AV mid-`initialize_once()`, aborting `Feature 5`, `refresh_title_tag()`, and the hot-reload thread!
   - **Rule for Future Updates:** **ALWAYS** grep ALL headers for raw `exe_base + 0x` and direct IAT writes (`gl_state_turbo.hpp`, `dllmain.cpp`) and verify/defer them before testing a new CSP version!
2. **All-or-Nothing Hook Rollback Blocking Active Features (`Feature 2`):**
   - `if (ok_lo && ok_lm && ok_st)` uninstalled verified `PWLayerManager::SetCurrentLayer` + `SelectSubTool` simply because optional `URLayerOrderView::SetCachedCur` was `0x0ULL`.
   - **Rule:** Never let an optional secondary hook roll back primary verified hooks.
3. **`ApplyWorkspace` (`kRvaApplyWorkspace`) Is Mandatory for `Window -> CSP Turbo`:**
   - If `kRvaApplyWorkspace` is `0x0ULL`, the native CSP Dockable Palette never registers into CSP's `Window` menu. Always locate `URApp::ApplyWorkspace` in Wave 1 (identify via `.pdata` size ~`4400-5500 B`, `push rbx..r15; sub rsp, ...`, and `[rcx+0x530]` check).
4. **Tail-Jump Direct Pointers (`g_fn_show_window_tail`):**
   - Never assume a tail-jump target stays at a fixed offset from `ShowWindowInner`; always `dumpbin /disasm` `ShowWindowInner` to read the exact `jmp` destination (`0x1B6F1B0` in `5.2.1.0`).
5. **Leaf Functions Cannot Be Inline-Hooked (`14B` Trampoline Requirement):**
   - Functions `<14` bytes (like `PWTimeLine::GetCurrentFrame`/`SetCurrentFrame`, 6 bytes) can be called directly via function pointer, never inline-hooked.
6. **Stale Helper RVAs Inside Active Engines (`0xC000001D` Startup Crash & Latent Traps):**
   - **Symptom:** All 71 hooks installed cleanly (`SESSION_HOOKS_DONE`), then CSP immediately crashed with `STATUS_ILLEGAL_INSTRUCTION (0xC000001D)` at `CLIPStudioPaint.exe+0x8A14C0` (caught verbatim by `tmp/csp_turbo_crash_trace.log`).
   - **Root Cause:** Active engines whose entry-point hook was migrated to `5.2.1.0` still held unmigrated `5.1.5.0` `exe_base + 0x...` internal helper pointers:
     - `freeze_killers_v27.hpp` (Engine 21b `SQLiteSchemaCacheFastSkip`): called `5.1.5.0` `PWString::Length (0x8A14C0)` & `Data (0x20EB3F0)` -> **replaced with zero-RVA inline `PWString` getters!**
     - `file_load_turbo.hpp` (Engine 34a `ExternalChunkIndexCache`): held 10 `5.1.5.0` `sqlite3_*` + `PWStream*` helpers -> **migrated to verified `5.2.1.0` RVAs!**
     - `dllmain.cpp` (Engine 60 `fast_mark_rect_dirty_seh`): held `5.1.5.0` `fn_te_notify (0x20F9F20)` & `fn_mark_partial (0x343DB90)` -> **migrated to `0x21909B0` & `0x34D12C0`!**
     - `dllmain.cpp` (Engine 56v2 `detour_scoped_lock_ctor`): compared `_ReturnAddress()` against `5.1.5.0` `CompositeSingleLayer` RVAs (`0x25124E0..0x2514E00`) & called `5.1.5.0` `HasProp/GetPropPtr` -> **deferred alongside Engine 15/25 (Composite)!**
   - **Rule for Future Updates:** Run a PE-alignment & section audit over **EVERY `exe_base + 0x...` inside EVERY active engine header** (confirming every `.text` helper is preceded by `CC`/`90`/`C3` alignment and disassembled in the target binary), AND check any `_ReturnAddress()` RVA comparisons!
7. **Clear Boot Crash-Loop Guard Flag After Fixing a Startup Crash:**
   - Whenever `tmp/csp_turbo_crash_trace.log` records a crash within 15s of boot (`turbo_involved=1`), `version_and_trace.hpp` writes `tmp/csp_turbo_boot_crash_guard.flag` so the next launch runs safe stock passthrough once. **Delete `tmp/csp_turbo_boot_crash_guard.flag` after rebuilding the fix** so the verification launch loads hooks immediately!
8. **Twin-Prologue Helpers (`PWView::ConvertToWindow` `0x19F4A30` vs `0x19F5010`):**
   - **Symptom:** `Window -> CSP Turbo` registered (`menu_diag=0xFF`), opened a native dockable palette, but rendered **completely blank** (`Live Turbo windows found (0)`), and the **Timeline Temp Loop** toolbar button never appeared.
   - **Root Cause:** `PWView::ConvertPointDoubleToWindow` (`0x19F4A30`) and `PWView::ConvertRectToWindow` (`0x19F5010`) are both 739 bytes with identical 160-byte RIP-masked prologues; only their inner callee differs (`cvtdq2pd`/`addsd` for `double[2]` vs `movups` + `PWRect::Offset` for `int32[4]`). Passing `int32_t loc_rc[4]` to `0x19F4A30` filled `win_rc` with IEEE-754 double garbage so `w < 32` prevented `CSPTurboFeaturesPanelV1` creation.
   - **Permanent Guard:** `scripts/build_csp_symbol_map.py` Step 8 inspects the inner callee bytes (`0F 10` rect vs `F3 0F E6` double) to disambiguate `PWView::ConvertToWindow` automatically, and `verify_csp_turbo_dll.py` asserts it every build.

---

## 4. Hybrid Self-Healing Address & Offset Library (`v3.7.0+`)

Starting in **`v3.7.0`**, active engines and `dllmain.cpp` no longer depend on hardcoded per-version RVAs or struct offsets:

1. **Layer 1 — Zero-Migration Runtime PE & RTTI Resolvers (`cpp/csp_turbo/src/csp_symbol_table.hpp`):**
   - Resolves Win32 IAT slots (`gdi32.dll`, `user32.dll`, `kernel32.dll`) directly from the live PE Import Directory (`<1 ms`).
   - Resolves MSVC x64 RTTI vtables (`PWView`, `PWSash`, `PWCanvasModel`, `PWZLibSwapCompressor`, `PWTimeControllBarView`, `PWTimeLineLayoutView`, `PWActionController`) directly from `.data`/`.rdata` (`<2 ms`).
2. **Layer 2 — Per-Build Versioned Symbol & Struct Map (`profiles/csp_<sha8>.map`):**
   - Generated in **~0.15 s** by `scripts/build_csp_symbol_map.py` from `profiles/csp_5.2.1.0_symref.json` (160B RIP-masked fingerprints + RTTI slots + pure-Python x64 machine-code struct-offset & callee extractors for `PWLayer`, `URApp`, `PWTimeLinePlayer`, `PWTimeControllBarView`, `PWSash`, `ShowWindowInner::Tail`, `TileEntry::Notify/MarkPartialDirty`, `PWView::ConvertToWindow`).
   - Validated against live host EXE SHA-256 on boot; all 72 active hooks + 69 helpers + 2 globals + 19 struct offsets are loaded into `g_sym_table` / `g_csp_structs` — **future CSP updates need zero C++ rebuilds** once `profiles/csp_<new_sha8>.map` exists!
3. **Layer 3 — Atomic Engine Gates & Safe Auto-Resolve on New Updates:**
   - Multi-symbol engines use `g_sym_table.require_engine(...)`: if any hook prologue, helper, global, struct offset, or vtable is missing, ONLY that engine skips cleanly while the rest of CSP-Turbo runs normally.
   - On an unknown `CLIPStudioPaint.exe` update, CSP boots safely in **stock passthrough** and (when `[migration] auto_resolve_new_version=1`) spawns `scripts/build_csp_symbol_map.py --auto` once in the background to generate `profiles/csp_<new_sha8>.map` for the very next launch!

---

## 5. Repeatable Checklist for Future CSP Updates

1. **Install New CSP Update & Launch Once (Zero-Touch Auto-Resolve):**
   - `version_and_trace.hpp` safely boots in stock passthrough, writes `pending_csp_update.json`, and spawns `py -3 scripts/build_csp_symbol_map.py --auto` once in the background to generate `profiles/csp_<new_sha8>.map` + `csp_symbol_map_report.txt`.
2. **Relaunch CSP:** `CspSymbolTable` automatically loads `profiles/csp_<new_sha8>.map` (matching the new EXE SHA-256), verifies every hook prologue byte-for-byte, populates `g_csp_structs`, and activates every engine whose atomic `require_engine(...)` gate passes — **no C++ rebuild required!**
3. **Manual Inspect / Refresh (Only if `csp_symbol_map_report.txt` reports `[MISS]`):**
   - Run `py -3 scripts/build_csp_symbol_map.py --exe "<path-to-CLIPStudioPaint.exe>"` and review `csp_symbol_map_report.txt`.
   - Run `py -3 scripts/audit_active_rvas.py` to confirm 0 stray hardcoded helper RVAs in active headers.
4. **If C++ Code Changes Are Made — Build & Verify All 3 Gates:**
   - `& .\cpp\csp_turbo\build.ps1` (0 errors/warnings)
   - `py -3 scripts/verify_csp_turbo_dll.py` (all hooks + symbol map byte-for-byte + `LoadLibrary` smoke test)
   - `& .\cpp\csp_turbo\build\csp_turbo_tests.exe` (`ALL TESTS PASSED BIT-EXACT!`)
5. **First Live Launch Check:** Inspect `tmp/csp_turbo_version_trace.log` for **`SESSION_HOOKS_DONE`** and `sym_map=1`, confirm `[Turbo 3.7]` appears in the title bar, confirm **Window -> CSP Turbo** renders its controls cleanly, and confirm the **Timeline Temp Loop** button appears on the timeline bar.
