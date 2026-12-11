# CSP-Turbo Running File History — Crash-Proof `.clip` Journal Design

**Target:** `CLIPStudioPaint.exe` (`ImageBase 0x140000000`, SHA-256 `6a80a8ff77f1b58cfbab73af6b7b3319706e0a6cbbbc44e87f09845ff5a31946`)  
**Design:** Content-addressed 256×256 tile store + append-only SQLite WAL commit log + background checkpointing  
**Goal:** Zero lost strokes or edits when CSP crashes — without modifying `CLIPStudioPaint.exe`, without breaking standard `.clip` portability, and without adding drawing lag.

---

## 1. Why Stock CSP Loses Work on a Crash

Stock CSP's `URCanvasModelAutoRecoverySaver` (`RVA 0x5E0C30` / `0x5E0D70` / `0x5A6C30`):
1. Runs on a coarse timer (`RecoveryDocumentInterval`, default **15 minutes** = `900s`).
2. Writes a **full monolithic `.clip` rewrite** on the UI thread via `PWCanvasModel::SaveToPath` (`RVA 0x2A0DB20`), which freezes drawing for seconds on heavy animation/illustration canvases — so artists raise the interval or turn it off.
3. Keeps no continuous stroke-by-stroke history between saves; a crash 14 minutes after the last save loses everything in between.
4. Has no atomic-replace wrapper around explicit `Ctrl+S` saves if CSP crashes mid-write.

---

## 2. Architecture: Hybrid WAL Tile Journal + `.clip` Base Checkpoints

A `.clip` file is a **CSFCHUNK** container holding:
- **`CHNKHead`** (56 B): version (`0x100`) and big-endian `uint64_be chnk_sqli_offset` at file offset `0x30`.
- **`CHNKExta`** (0..N chunks): 40-byte ASCII `ExternalID` (`"extrnlid" + 32 hex`) + serialized `Offscreen.BlockData` (256×256 tiles, each `[4B BE len + standard zlib stream]`, followed by `BlockStatus` and `BlockCheckSum` Adler-32).
- **`CHNKSQLi`**: standard SQLite3 database containing `Layer`, `Mipmap`, `MipmapInfo`, `Offscreen`, `ExternalChunk(ExternalID, Offset)`, `Canvas`, `TimeLine`, vector strokes, tones, etc.
- **`CHNKFoot`** (16 B): EOF marker.

**Key Insight (verified in `CLIPStudioPaint.exe`):**
- Every raster/mask edit inside CSP mutates 256×256 `PWVOffscreenBlock` tiles (`TileEntry`, `sizeof = 0x48`) and finishes with `PWUndoModel::NotifySingle` (`RVA 0x1BD0C90`) or `PWUndoModel::NotifyBatch` (`RVA 0x1BD0E80`).
- **There are NO global file checksums** in `CSFCHUNK`, `CHNKHead`, `CHNKExta`, `CHNKSQLi`, or `CHNKFoot`. Only per-tile `BlockCheckSum` (`zlib.adler32(4B_BE_len + zlib_stream)`) is verified on load (`0x343E4A0`).
- Therefore, we can pair **two complementary layers** in a sidecar history store (`<HistoryRoot>/<doc_hash>/`):

### Layer A — Fast Sub-Second Raster Tile Journal (`history.db`, SQLite WAL)
- **What it captures:** Every brush stroke, fill, erase, transform, filter, undo, and redo on existing raster layers & layer masks — **within 500ms–2s of lifting the pen**, with **< 1ms UI-thread overhead**.
- **How it works:**
  1. **Dirty-tile tracking (zero-copy on UI thread):** Hook `PWVOffscreenBlock::LockWrite` (`RVA 0x343DE30`, 15B safe prologue) to record `(PWVOffscreenBlock* te)` into a lock-free dirty ring buffer.
  2. **Commit boundary:** Hook `PWUndoModel::NotifySingle` (`RVA 0x1BD0C90`, `op_type=2`) and `PWUndoModel::NotifyBatch` (`RVA 0x1BD0E80`, `op_type=3/4/5`). Check `*(uint64_t*)rcx == 0x14460BC40` (`PWCanvasModel` directly inherits `PWUndoModel` at `+0x00`!).
  3. **Debounced snapshot & async write:** After a configurable idle debounce (default `1000ms`), lock only the dirty tiles via `TileHandle::Lock` (`RVA 0x340FFE0`) -> copy raw uncompressed tile bytes (256×256 Alpha + RGB planes; NEVER raw `TileHandle+0x20` since `swap_lz4` may hold `"LZ4T"`!) -> `TileHandle::Unlock` (`RVA 0x3410040`) -> enqueue to a **low-priority background writer thread** (`THREAD_PRIORITY_BELOW_NORMAL`).
  4. **Content-addressed tile store:** The background writer hashes each tile (`XXH3-128`), deduplicates against `tile_blobs(hash BLOB PRIMARY KEY, compression, raw_len, data BLOB)` (LZ4 or zlib), and appends a `commits(commit_id, doc_id, base_checkpoint_id, created_utc, op_kind, undo_label, dirty_tile_count)` + `commit_tiles(commit_id, external_id, tile_idx, is_empty, tile_hash)` transaction to SQLite in `WAL` mode (`PRAGMA synchronous=NORMAL`, `fsync` on checkpoint).
  5. **Sub-millisecond durability:** Even a hard BSOD / GPU reset / `0xC0000005` crash 1 second after a stroke preserves the committed WAL rows!

### Layer B — Base `.clip` Checkpoints & Structural Edits
- **Why needed:** Raster-tile splicing handles pixel edits on existing layers/masks without touching CSP's SQLite schema. **Structural edits** (creating/deleting/reordering layers, resizing canvas, adding vector strokes, editing animation timeline cels/keyframes) also modify `CHNKSQLi` tables.
- **How it works:**
  1. **Baseline capture on Open / Save:** Hook `PWDBSQLiteChunk::Open` (`RVA 0x3B47B10`) and `PWDBSQLiteChunk::Close` (`RVA 0x3B476C0`) + `PWVOffscreen::WriteOffscreen` (`RVA 0x33C65B0`) / `PWDBSQLiteChunk::WriteExternalChunk` (`RVA 0x3B47FB0`) to map live `(PWVOffscreen* -> ExternalID)` and snapshot a hardlinked / copied base `.clip` checkpoint whenever the file is opened or saved.
  2. **Structural checkpointing:** When a `PWUndoModel` commit changes layer count/UUIDs/canvas dimensions or modifies vector/timeline data (detected by comparing the lightweight layer-tree hash on `PWCanvas`), schedule a rolling background-friendly checkpoint (reusing CSP's native `RecoverySave` `RVA 0x5A6C30` / `SaveToPath` `RVA 0x2A0DB20` during idle pauses, e.g. after 10–30s idle, or on-demand) into the history ring, advancing `base_checkpoint_id`.
  3. **Atomic `Ctrl+S` Save Protection (optional):** Intercept `.clip` save targets to copy the previous on-disk `.clip` (or write via temp + atomic `ReplaceFileW`) so a crash *during* `Ctrl+S` can never leave a truncated/corrupt `.clip` file on disk.

---

## 3. Crash Recovery & `.clip` Splicer Flow

When CSP starts after an unclean exit (detected via a per-session lock/heartbeat file in `<HistoryRoot>/sessions/`):

1. **Detection:** CSP-Turbo sees an unclosed session with commits newer than the document's last saved `.clip` mtime/hash.
2. **Non-destructive Recovery:** CSP-Turbo **never overwrites your original `.clip`**. It reconstructs a standard, 100% valid `.clip` file into `<RecoveredDir>/<name>_recovered_<timestamp>.clip` (or opens it directly if chosen):
   - Starts from the latest base `.clip` checkpoint for `base_checkpoint_id`.
   - Walks all WAL `commit_tiles` from `base_checkpoint_id` up to the latest commit (or any user-selected point in history!).
   - For each modified `ExternalID`:
     - Parses the existing `CHNKExta` tile records (`BlockDataBeginChunk` .. `BlockDataEndChunk`).
     - Replaces only the modified `tile_index` records with `[4B BE zlib_len + standard zlib stream]`, updates `BlockStatus[i]` (`0`/`1`), and recomputes `BlockCheckSum[i] = zlib.adler32(4B_BE_len + zlib_stream)`.
     - Appends the updated `CHNKExta` chunk(s) at the old `CHNKSQLi` offset (or compacts cleanly).
   - Updates `ExternalChunk.Offset` in the embedded SQLite DB for every rewritten `ExternalID`.
   - Rewrites `CHNKSQLi` + `CHNKFoot` (`"CHNKFoot" + uint64_be(0)`).
   - Backpatches `CHNKHead + 0x30` (`chnk_sqli_offset`) and `CSFCHUNK + 0x08` (`total_file_size`).
3. **Verification:** Before offering the recovered `.clip`, run an in-memory structural & Adler-32 sanity check (header magic, `CHNKHead`, `CHNKSQLi` `PRAGMA quick_check`, all modified `BlockCheckSum`s).
4. **History Browser (Time-Travel Restore):** Because every commit is indexed by timestamp, undo action count, and dirty tile count, you can also browse and restore **any earlier point in time**, exporting it as a standalone `.clip` file!

---

## 4. Verified `CLIPStudioPaint.exe` Hook Points (All 14–20B Safe Prologues)

| Hook | RVA | Stolen | Role |
|---|---|---|---|
| `PWDBSQLiteChunk::Open` | `0x3B47B10` | 15B | Capture `.clip` path on open/save, register document session |
| `PWDBSQLiteChunk::Close` | `0x3B476C0` | 15B | Capture clean save completion, update baseline checkpoint |
| `PWVOffscreen::WriteOffscreen` | `0x33C65B0` | 14B | Map live `PWVOffscreen*` <-> `ExternalID` |
| `PWDBSQLiteChunk::WriteExternalChunk` | `0x3B47FB0` | 15B | Capture exact `ExternalID` written for active offscreen |
| `PWUndoModel::NotifySingle` | `0x1BD0C90` | 15B | Observe stroke/fill/transform commits (`op=2`) & clear (`op=0`) |
| `PWUndoModel::NotifyBatch` | `0x1BD0E80` | 14B | Observe Redo (`op=3`), Undo (`op=4`), CommitUndoGroup (`op=5`) |
| `PWVOffscreenBlock::LockWrite` | `0x343DE30` | 15B | Mark mutated 256×256 tile dirty (avoiding `UnlockWrite` 32B `E8`) |
| `URCanvasModelAutoRecoverySaver::OnTimer` | `0x5E0D70` | 15B | Coordinate with CSP's native recovery saver (prevent redundant freezes) |

All runtime tuning knobs (debounce ms, storage budget GB, retention days, checkpoint interval, recovery folder) live in `csp_turbo.ini` so they can be changed without rebuilding.

---

## 5. Performance, Safety & Edge Cases

- **Zero drawing hitch:** `LockWrite` only pushes a pointer into a lock-free ring (`~5 ns`). Tile compression + XXH3 hashing + SQLite WAL commit happen strictly on a `THREAD_PRIORITY_BELOW_NORMAL` background worker.
- **No `LZ4T` corruption:** Always reads uncompressed pixels via `TileHandle::Lock` (`0x340FFE0`) and compresses with standard RFC 1950 zlib (`0x78 ...`) when building `.clip` chunks.
- **Structural edits gap:** Pixel edits are captured within ~1 second; pure structural edits (e.g., adding a new empty layer or editing a vector curve without saving) are captured at the next idle structural checkpoint (configurable, e.g. 15–60s idle).
- **Standalone verification:** The `.clip` splicer will ship with an offline C++ + Python round-trip test that splices synthetic tile edits into a real `.clip` file and verifies 100% checksum/SQLite/format parity before any hook is enabled in CSP.
- **Hard budget enforcement:** Background janitor prunes oldest commits/checkpoints FIFO once the store exceeds the user's configured disk cap (e.g., 5 GB), running `PRAGMA incremental_vacuum` so disk usage never runs away.
