# CSP-Turbo Crash Hardening, Fault Circuit Breakers & Recovery Architecture

## 1. Crash-Resistance Design Goals

1. **Eliminate avoidable crashes and freezes** across hook publishing, background workers, GPU/3D compositing, palette dock mutations, UI window procedures, and input handling.
2. **Isolate faults cleanly back to stock behavior**: when an unexpected SEH fault or C++ exception occurs inside a CSP-Turbo engine, the per-engine `ShieldEngine` circuit breaker (`CrashShieldRegistry`) absorbs the fault safely, trips after crossing its configured threshold, and falls back to stock Clip Studio Paint behavior without crashing or corrupting state.
3. **Never leave unrecoverable artwork on a genuine host crash**: guarantee `clean_exit = 0` tracking, non-blocking WAL checkpoints, deferred `.pre_save.clip` atomic-guard verification, allocation-free emergency `.ctem` tile sidecar flushing, and fault-tolerant snapshot reconstruction.

---

## 2. Shared Cross-Generation Infrastructure (`crash_shield.hpp`)

- **`FatalCrashLatch`**: backed by a process-wide named section (`Local\CSPTurboFatalLatch_<pid>`) plus process-local atomic state so fatal crashes observed in any hot-reload generation prevent clean-exit marking or atomic-guard deletion anywhere in the process.
- **`BusyOpTracker` / `ScopedBusyOp`**: cross-generation atomic ref-counted bitmask (`Save`, `BrushStroke`, `Playback`, `CompositeOr3D`, `FloodFill`, `ModalDialog`, `WorkspaceApply`, `HotReload`, `StockToggle`) so hot-reload, destructive cleanup, and emergency recovery can observe active operations lock-free.
- **Exception Unwind Safety**: `ScopedTlsBool`, `ScopedTlsDepth`, and `ScopedTlsAssign` replace manual TLS enter/leave decrements so C++ exceptions or early returns cannot corrupt depth counters or leave hot-path detours stuck open.
- **Per-Engine `CrashShieldRegistry`**: 21 isolated `ShieldEngine` slots (`UiInput`, `DocksLayout`, `CommandBar`, `BrushSizeLock`, `ExpandedActions`, `SmartFill`, `RedoRecovery`, `PlaybackScrub`, `TempLoop`, `TimelineParity`, `TimelineUi`, `LayerPopup`, `GpuViewportFlip`, `GpuPlayback`, `GpuTimeline`, `Gl3D`, `Compositor`, `Resamplers`, `FileIoSqlite`, `FileHistory`, `WorkerPool`). Configurable at runtime via `[crash_shield]` in `csp_turbo.ini` (`crash_shield_enabled`, `crash_shield_trip_threshold`, `crash_minidump_enabled`, `crash_emergency_flush_ms`) and telemetry reported under `crash_shield:` in `csp_wave_b_stats.log`.

---

## 3. VEH-Assisted Unhandled Exception Handler & Atomic Hook Publication

- **VEH-assisted UEF (`version_and_trace.hpp`)**: `AddVectoredExceptionHandler(0, ...)` re-asserts `SetUnhandledExceptionFilter` right before OS unwind so host/CRT filter overwrites cannot suppress crash reporting, handles non-recoverable `STATUS_STACK_OVERFLOW` and `STATUS_HEAP_CORRUPTION` directly (with per-thread `SetThreadStackGuarantee(32768)` and zero heap allocation on heap corruption), and serializes simultaneous crashing threads through an atomic crash gate.
- **Atomic x64 Hook Publishing (`hook_x64.hpp/.cpp`)**: executable trampolines and `VirtualProtect` RWX->RX hardening are published before writing inline jumps with `FlushInstructionCache`, with deterministic rollback if patching or allocation fails.
- **Crash dumps (`version_and_trace.hpp`)**: the exception record passed to `MiniDumpWriteDump` has the 4-byte packing of `dbghelp.h` (checked at compile time). The dump runs on a helper thread and the crash waits for it at most 10 seconds, so a held loader lock cannot freeze Clip Studio Paint. If the dump fails it is tried once more without the exception, the result goes into the crash trace as `MiniDump: ...`, and empty dumps are deleted so that they never take the place of the three newest real ones.

---

## 4. UI / Input / Worker / GPU Path Hardening

- **UI Window Procedures**: Every `LRESULT CALLBACK` window and subclass procedure across CSP-Turbo UI/panel headers and `dllmain.cpp` is `noexcept`, validates `WM_NCCREATE` `CREATESTRUCTW*`, guards `SendMessageW`/`PostMessageW` targets with `IsWindow(...)`, and routes through an outer `try / catch (...)` trampoline (enforced automatically by static lint in `scripts/verify_csp_turbo_dll.py`).
- **CSP Pointer & Callback Guards**: PreTranslate handlers, layer/timeline observers, palette/dock mutations, Smart Fill retro-unfill, GPU playback/present, and OpenGL 3D paths isolate raw CSP object reads inside `static` POD SEH leaf helpers (respecting MSVC `/EHsc` separation of `__try` from C++ object unwinding) and trip back cleanly to stock CSP on fault.
- **Non-UI Cross-Thread Handoff**: `apply_live_toggle`, `reload_runtime_config_if_changed`, and deferred hot-reload check thread affinity (`GetWindowThreadProcessId(mh) != cur_tid`) before posting messages to avoid self-repost loops.
- **Brush packets without a stroke (`shift_line_pressure.hpp`, `brush_stroke_guard.hpp`)**: a held-back Shift press that ends without a stroke (other tool, other canvas, settings change, closed canvas, refused replay) swallows its drags and gives the pen capture back at the MouseUp. For every other cause, such as a hot reload in the middle of the press, the drag and MouseUp detours check in Clip Studio's stroke pool that a stroke was begun. The check is off when the code sites it relies on differ. The last packet, the cause and the counters are in the `shift_line_pressure:` stats line and as `brush_guard:` in the diagnostic log and the crash trace.

---

## 5. Guaranteed Crash File Recovery Pipeline (`history_journal.hpp`, `running_file_history.hpp`)

1. **Fatal Clean-Exit Protection**: `FatalCrashLatch::is_fatal_crash_cross_gen()` blocks `mark_clean_exit_fast()`, `HistoryJournalStore::mark_clean_exit_now()`, and `HistoryJournalStore::close(true)` so crashed sessions keep `clean_exit = 0`.
2. **Deferred Atomic Guard Verification**: Closing a `.clip` enqueues background verification (`VerifyAtomicGuard` / `SnapshotCheckpoint`); `.pre_save.clip` backups are deleted **only** after `verify_clip_file(..., check_sqlite=true)` passes and no fatal crash is latched.
3. **Lock-Free Emergency `.ctem` Sidecar Flush & Next-Boot Ingestion**:
   - Double-buffered POD layer spans (`AuxState::PodOffscreenSpan`) and document metadata are published lock-free.
   - `emergency_crash_flush_noexcept()` reads pending dirty tile addresses from `dirty_ring_` using static POD scratch and SEH pixel readers (zero mutexes, zero heap allocations, zero SQLite calls) and flushes `<HistoryRoot>/emergency_sidecars/*.ctem` with IEEE CRC32 header + per-record payload checksums.
   - On next startup, `HistoryJournalStore::ingest_emergency_sidecars()` verifies header/payload CRCs (tolerating torn tails while salvaging intact preceding records), commits recovered tiles into SQLite WAL under an unacknowledged dead session, and deletes the consumed `.ctem`.
4. **Read-Only Crash Discovery & `best_effort` Reconstruction**:
   - `find_unclean_crash_recoveries()` is strictly read-only, ignores active CSP PIDs, walks back past missing checkpoints to the newest intact checkpoint on disk, validates `.pre_save.clip` headers, and only marks sessions `clean_exit = 2` upon explicit acknowledgement.
   - `reconstruct_snapshot_to_clip(..., best_effort=true)` skips corrupted/missing tile blobs and falls back to verified base checkpoint copies if splicing fails.

---

## 6. Automated Verification Coverage

- **In-Process Chaos Suite (`T1`–`T8`)**: validates circuit breaker thresholds & isolation, cross-thread `BusyOpTracker`, exception-safe TLS guards, `FatalCrashLatch` protection, read-only crash discovery & dead-checkpoint fallback, `best_effort` corrupt-tile reconstruction, truncated `.ctem` flush/ingest/bit-exact tile recovery, deferred `atomic_guard` verification, and null-param `WM_NCCREATE` resilience (`HWND_MESSAGE`).
- **Isolated Child-Process Real Crashes (`C1`–`C6`)**: spawns silent (`CREATE_NO_WINDOW`) child processes executing real unhandled AV (`0xC0000005`), hostile `SetUnhandledExceptionFilter` clobber recovery, real stack overflow (`0xC00000FD`), real mid-edit AV with `.ctem` emergency sidecar flush -> next-boot `.clip` recovery, simultaneous dual-thread AV serialization, and simulated heap corruption (`0xC0000374`).
- **Later additions**: `T9` and `C8` read the exception back from a written crash dump, `T10` runs every way a held-back press can lose its stroke through the real packet routing, `T11` covers the stroke check on fake memory.
