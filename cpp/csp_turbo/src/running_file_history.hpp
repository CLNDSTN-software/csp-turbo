#pragma once

#include "csp_symbol_table.hpp"

#include "auto_tool_switch.hpp"
#include "clip_save_turbo.hpp"
#include "config_and_stats.hpp"
#include "csp_native_palette_host.hpp"
#include "csp_theme.hpp"
#include "history_journal.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <wincodec.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "msimg32.lib")

namespace csp_turbo {

// ============================================================================
// FEATURE 4 (v3.3): Crash-Proof Running File History for .clip
//
// Verified against CLIPStudioPaint.exe (SHA-256 6a80a8ff...):
//   - PWDBSQLiteChunk::Open             @ RVA 0x3B47B10 (15B safe)
//   - PWDBSQLiteChunk::Close            @ RVA 0x3B476C0 (15B safe)
//   - PWUndoModel::NotifySingle         @ RVA 0x1BD0C90 (15B safe)
//   - PWUndoModel::NotifyBatch          @ RVA 0x1BD0E80 (14B safe)
//   - PWVOffscreenBlock::LockWrite      @ RVA 0x343DE30 (15B safe)
//   - URCanvasModelAutoRecoverySaver::OnTimer @ RVA 0x5E0D70 (15B safe)
//   - Direct helper calls (non-hooked):
//       TileHandle::Lock   @ RVA 0x340FFE0
//       TileHandle::Unlock @ RVA 0x3410040
//   - Pure-POD SEH readers for all CSP structs (zero STL inside __try!).
// ============================================================================

using DbChunkOpenFn   = int32_t(__fastcall*)(void* self, const void* pw_path, int32_t mode);
using DbChunkCloseFn  = void(__fastcall*)(void* self);
using UndoNotify1Fn   = void(__fastcall*)(void* self, int32_t op_type, int32_t merged, void* sp_action);
using UndoNotifyBFn   = void(__fastcall*)(void* self, int32_t op_type, void* vec_actions);
using BlockLockWrFn   = void*(__fastcall*)(void* self, int32_t arg2);
using AutoRecTimerFn  = void(__fastcall*)(void* self, void* evt);
using TileHandleLockFn   = uint8_t*(__fastcall*)(void* handle, int32_t mode);
using TileHandleUnlockFn = void(__fastcall*)(void* handle);

class RunningFileHistoryEngine {
public:
    static constexpr uint32_t kDirtyRingSize = 16384; // power of 2
    static constexpr UINT     kMsgFlushDirty = WM_APP + 0x61;
    static constexpr UINT     kMsgShowCrash  = WM_APP + 0x62;
    static constexpr UINT_PTR kTimerDebounce = 101;
    static constexpr UINT_PTR kTimerCrashChk = 102;

    void init(uint8_t* exe_base, const TurboConfig& cfg, TurboStats* stats) {
        exe_base_           = exe_base;
        // Runtime RTTI-resolved PWCanvasModel vtable + CspSymbolTable TileHandle lock/unlock
        const uint64_t cm_vt = g_sym_table.vtable_rva("PWCanvasModel");
        canvas_model_vtable_ = cm_vt ? reinterpret_cast<uint64_t>(exe_base + cm_vt) : 0ULL;
        fn_tile_lock_        = g_sym_table.helper_fn<TileHandleLockFn>("TileHandle::Lock");
        fn_tile_unlock_      = g_sym_table.helper_fn<TileHandleUnlockFn>("TileHandle::Unlock");
        stats_              = stats;
        update_config(cfg);
        configure_palette_host(exe_base);

        if (!cfg.feature_file_history) return;

        std::string err;
        const std::wstring dir = cfg.history_dir[0] ? std::wstring(cfg.history_dir) : std::wstring(paths::history_dir());
        if (!store_.open(dir, err)) {
            return;
        }
        ready_.store(true, std::memory_order_release);

        // Start low-priority background writer & pruner thread
        stop_worker_.store(false, std::memory_order_release);
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        worker_thread_ = CreateThread(nullptr, 0, &RunningFileHistoryEngine::worker_proc, this, 0, nullptr);
    }

    void update_config(const TurboConfig& cfg) noexcept {
        enabled_.store(cfg.feature_file_history, std::memory_order_relaxed);
        debounce_ms_.store(cfg.history_debounce_ms, std::memory_order_relaxed);
        checkpoint_idle_sec_.store(cfg.history_checkpoint_idle_sec, std::memory_order_relaxed);
        budget_mb_.store(cfg.history_budget_mb, std::memory_order_relaxed);
        retention_days_.store(cfg.history_retention_days, std::memory_order_relaxed);
        atomic_save_.store(cfg.history_atomic_save, std::memory_order_relaxed);
        crash_prompt_.store(cfg.history_crash_prompt, std::memory_order_relaxed);
        replace_autorec_.store(cfg.history_replace_stock_autorecovery, std::memory_order_relaxed);
    }

    void mark_session_running_fast() noexcept {
        if (!is_ready()) return;
        __try {
            store_.mark_session_running();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void mark_clean_exit_fast() noexcept {
        if (!is_ready()) return;
        __try {
            store_.mark_clean_exit_now();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void shutdown(bool process_terminating = false) {
        stop_worker_.store(true, std::memory_order_release);
        if (wake_event_) SetEvent(wake_event_);
        if (process_terminating) {
            // Under Windows Loader Lock (ExitProcess), background threads are already terminated by OS:
            // NEVER block in WaitForSingleObject or call DestroyWindow! Just record clean_exit=1 safely.
            mark_clean_exit_fast();
            ready_.store(false, std::memory_order_release);
            return;
        }
        if (worker_thread_) {
            WaitForSingleObject(worker_thread_, 4000);
            CloseHandle(worker_thread_);
            worker_thread_ = nullptr;
        }
        if (wake_event_) {
            CloseHandle(wake_event_);
            wake_event_ = nullptr;
        }
        HWND mh = msg_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (mh && IsWindow(mh)) {
            KillTimer(mh, kTimerDebounce);
            KillTimer(mh, kTimerCrashChk);
            DestroyWindow(mh);
        }
        store_.close(true);
        ready_.store(false, std::memory_order_release);
        palette_host_.shutdown();
    }

    bool register_native_palette_before_workspace(void* ur_app) noexcept {
        configure_palette_host(exe_base_);
        return palette_host_.register_native_palette_before_workspace(ur_app);
    }

    void on_after_first_workspace_applied() noexcept {
        palette_host_.on_after_first_workspace_applied();
    }

    void sync_if_native_ready() noexcept {
        palette_host_.sync_if_native_ready();
    }

    bool get_docked_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        return palette_host_.get_docked_clip_rect(target_hwnd, out_rc);
    }

    void flush_pending_resize_paint(HWND blit_hwnd) noexcept {
        palette_host_.flush_pending_resize_paint(blit_hwnd);
    }

    void rebind_palette_symbols(uint8_t* exe_base) noexcept {
        exe_base_ = exe_base;
        configure_palette_host(exe_base);
        palette_host_.hot_upgrade_from_env();
    }

    bool is_ready() const noexcept {
        return ready_.load(std::memory_order_acquire) && store_.is_open();
    }

    HistoryJournalStore& store() noexcept { return store_; }

    // Called from UI thread once CSP's main window is up (e.g. from layer/tool/prefs hooks)
    void ensure_ui_ready_and_check_crash(DWORD ui_tid) {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        if (ui_tid != 0 && GetCurrentThreadId() != ui_tid) return;
        ensure_msg_window_on_ui_thread();
        if (!crash_check_scheduled_.exchange(true, std::memory_order_acq_rel)) {
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh) SetTimer(mh, kTimerCrashChk, 2500, nullptr);
        }
    }

    // ------------------------------------------------------------------------
    // HOOK 1: PWVOffscreenBlock::LockWrite (0x343DE30) — ~5ns lock-free mark!
    // ------------------------------------------------------------------------
    void on_tile_lock_write(void* tile_entry) noexcept {
        if (!tile_entry || !ready_.load(std::memory_order_relaxed) || !enabled_.load(std::memory_order_relaxed)) return;
        // v3.7.33: 4-entry TLS dedup ring eliminates >95% of GetTickCount64() + atomic ring-index
        // contention when a brush dab bounces across 2-4 adjacent 256x256 tiles (6.2M+ writes/session!).
        struct DedupSlot {
            void*    te      = nullptr;
            uint64_t last_ms = 0;
        };
        thread_local DedupSlot tl_slots[4]{};
        thread_local uint32_t  tl_next = 0;
        thread_local uint32_t  tl_call_seq = 0;
        thread_local uint64_t  tl_cached_ms = 0;

        // Refresh tick every 32 calls (or on miss) to avoid redundant clock reads inside tight dab loops
        if ((++tl_call_seq & 31u) == 0u || tl_cached_ms == 0) {
            tl_cached_ms = GetTickCount64();
        }
        for (int i = 0; i < 4; ++i) {
            if (tl_slots[i].te == tile_entry) {
                if ((tl_cached_ms - tl_slots[i].last_ms) < 50ULL) return;
                tl_cached_ms = GetTickCount64();
                if ((tl_cached_ms - tl_slots[i].last_ms) < 50ULL) return;
                tl_slots[i].last_ms = tl_cached_ms;
                const uint32_t idx = dirty_write_idx_.fetch_add(1, std::memory_order_relaxed) & (kDirtyRingSize - 1u);
                dirty_ring_[idx].store(tile_entry, std::memory_order_release);
                return;
            }
        }
        tl_cached_ms = GetTickCount64();
        tl_slots[tl_next & 3u] = DedupSlot{ tile_entry, tl_cached_ms };
        ++tl_next;
        const uint32_t idx = dirty_write_idx_.fetch_add(1, std::memory_order_relaxed) & (kDirtyRingSize - 1u);
        dirty_ring_[idx].store(tile_entry, std::memory_order_release);
    }

    // ------------------------------------------------------------------------
    // HOOK 2: Layer selection / tree indexing (piggybacks on existing layer hook!)
    // Walks up to root layer & indexes every live PWLayer's render+mask PWVOffscreen
    // block range [blocks_beg, blocks_end) -> LayerUuid!
    // ------------------------------------------------------------------------
    void on_layer_tree_hint(const void* pw_layer, DWORD ui_tid) {
        if (!pw_layer || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        ensure_ui_ready_and_check_crash(ui_tid);

        // Throttle full layer-tree re-index to at most once every 250ms unless structural edit occurred
        const uint64_t now = GetTickCount64();
        const uint64_t prev = last_index_ms_.load(std::memory_order_relaxed);
        if (now - prev < 250ULL && !force_reindex_.load(std::memory_order_relaxed)) return;
        last_index_ms_.store(now, std::memory_order_relaxed);
        force_reindex_.store(false, std::memory_order_relaxed);

        index_layer_tree_from_any_layer(reinterpret_cast<const uint8_t*>(pw_layer));
    }

    // ------------------------------------------------------------------------
    // HOOK 3: PWDBSQLiteChunk::Open (0x3B47B10) & Close (0x3B476C0)
    // Tracks active .clip documents, performs Atomic Ctrl+S Save Guard, and
    // snapshots baseline .clip checkpoints asynchronously!
    // ------------------------------------------------------------------------
    void on_db_chunk_open_pre(void* db_chunk, const void* pw_path, int32_t mode, bool fast_copy = false) {
        if (!db_chunk || !pw_path || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        wchar_t path_buf[512]{};
        size_t len = 0;
        if (!read_pwstring_pod_seh(reinterpret_cast<const uint8_t*>(pw_path), path_buf, 512, len) || len < 6) return;
        std::wstring path(path_buf, len);
        if (!ends_with_clip_ci(path)) return;

        const bool is_internal_backup = is_internal_csp_backup_path(path);
        const bool is_history_own     = is_inside_dir_ci(path, store_.root_dir());
        if (is_history_own) return;

        const bool is_write_mode = (mode != 0); // CSP mode 0 = RO, non-zero = create/write

        // ATOMIC CTRL+S SAVE GUARD: before CSP overwrites an existing user .clip, keep a safe pre-save copy!
        std::wstring guard_path;
        if (is_write_mode && !is_internal_backup && atomic_save_.load(std::memory_order_relaxed) &&
            GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const std::string did = history_util::doc_id_from_path(path);
            guard_path = store_.atomic_guard_dir() + L"\\" + utf8_to_wide(did) + L".pre_save.clip";
            const bool copied = fast_copy
                ? (ClipSaveTurboEngine::fast_sequential_copy_file(path.c_str(), guard_path.c_str()) ||
                   CopyFileW(path.c_str(), guard_path.c_str(), FALSE) != 0)
                : (CopyFileW(path.c_str(), guard_path.c_str(), FALSE) != 0);
            if (copied) {
                if (stats_) stats_->history_atomic_guards.fetch_add(1, std::memory_order_relaxed);
            } else {
                guard_path.clear();
            }
        }

        std::lock_guard<std::mutex> lk(state_mtx_);
        OpenChunkInfo info{};
        info.path               = path;
        info.doc_id             = history_util::doc_id_from_path(path);
        info.is_write           = is_write_mode;
        info.is_internal_backup = is_internal_backup;
        info.atomic_guard_path  = guard_path;
        open_chunks_[db_chunk]  = std::move(info);

        if (!is_internal_backup) {
            active_doc_id_   = history_util::doc_id_from_path(path);
            active_doc_path_ = path;
        }
    }

    void on_db_chunk_close_post(void* db_chunk) {
        if (!db_chunk || !is_ready()) return;
        OpenChunkInfo info{};
        std::string cur_doc_id;
        std::wstring cur_doc_path;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auto it = open_chunks_.find(db_chunk);
            if (it == open_chunks_.end()) return;
            info = std::move(it->second);
            open_chunks_.erase(it);
            cur_doc_id   = active_doc_id_;
            cur_doc_path = active_doc_path_;
        }

        // Clean up atomic guard file now that CSP closed the .clip cleanly!
        if (!info.atomic_guard_path.empty()) {
            DeleteFileW(info.atomic_guard_path.c_str());
        }

        if (!enabled_.load(std::memory_order_relaxed)) return;
        if (GetFileAttributesW(info.path.c_str()) == INVALID_FILE_ATTRIBUTES) return;

        // Enqueue background baseline checkpoint + ExternalID extraction!
        BgTask task{};
        task.kind = BgTask::Kind::SnapshotCheckpoint;
        if (info.is_internal_backup) {
            // Captured CSP idle recovery checkpoint -> associate with currently active document!
            if (cur_doc_id.empty()) return;
            task.doc_id        = cur_doc_id;
            task.original_path = cur_doc_path;
            task.source_clip   = info.path;
            task.reason        = "idle_structural";
            structural_dirty_.store(false, std::memory_order_relaxed);
        } else {
            task.doc_id        = info.doc_id;
            task.original_path = info.path;
            task.source_clip   = info.path;
            task.reason        = info.is_write ? "save" : "open";
            if (info.is_write) structural_dirty_.store(false, std::memory_order_relaxed);
        }
        enqueue_bg_task(std::move(task));
    }

    // ------------------------------------------------------------------------
    // HOOK 4: PWUndoModel::NotifySingle (0x1BD0C90) & NotifyBatch (0x1BD0E80)
    // Fires right after every stroke, fill, transform, undo, redo, or group edit!
    // ------------------------------------------------------------------------
    void on_undo_commit(void* undo_model, int32_t op_type, DWORD ui_tid) {
        if (!undo_model || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        if (op_type == 0) return; // stack clear

        // Verify this PWUndoModel IS a PWCanvasModel (inherits at +0x00, vtable 0x14460BC40!)
        uint64_t vt = 0;
        if (!read_u64_seh(undo_model, vt) || vt != canvas_model_vtable_) return;

        ensure_ui_ready_and_check_crash(ui_tid);
        last_edit_tick_.store(GetTickCount64(), std::memory_order_relaxed);
        pending_op_kind_.store(op_type, std::memory_order_relaxed);
        force_reindex_.store(true, std::memory_order_relaxed);

        // Arm debounce timer on UI thread (default 1000ms after pen lift!)
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && (ui_tid == 0 || GetCurrentThreadId() == ui_tid)) {
            uint32_t deb = debounce_ms_.load(std::memory_order_relaxed);
            if (deb < 250) deb = 250;
            if (deb > 10000) deb = 10000;
            SetTimer(mh, kTimerDebounce, deb, nullptr);
        }
    }

    // ------------------------------------------------------------------------
    // HOOK 5: URCanvasModelAutoRecoverySaver::OnTimer (0x5E0D70)
    // Suppresses CSP's 15-min UI-blocking AutoRecovery freeze during raster work,
    // allowing it ONLY when a structural edit needs an idle base checkpoint!
    // ------------------------------------------------------------------------
    bool should_suppress_stock_autorecovery() noexcept {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return false;
        if (!replace_autorec_.load(std::memory_order_relaxed)) return false;

        // If a structural change occurred AND user has been idle >= checkpoint_idle_sec, allow ONE clean save!
        const uint32_t idle_sec = checkpoint_idle_sec_.load(std::memory_order_relaxed);
        if (idle_sec > 0 && structural_dirty_.load(std::memory_order_relaxed)) {
            const uint64_t last_ed = last_edit_tick_.load(std::memory_order_relaxed);
            const uint64_t now = GetTickCount64();
            const bool lbtn_down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            if (!lbtn_down && last_ed > 0 && (now - last_ed) >= static_cast<uint64_t>(idle_sec) * 1000ULL) {
                return false; // let CSP write one clean structural checkpoint during idle pause!
            }
        }
        if (stats_) stats_->history_autorec_suppressed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // ------------------------------------------------------------------------
    // Dark-Themed Time-Travel History Browser & Crash Recovery UI
    // ------------------------------------------------------------------------
    static void open_clip_directly_in_csp(const std::wstring& clip_path) noexcept {
        if (clip_path.empty()) return;
        wchar_t exe_path[MAX_PATH]{};
        const DWORD n = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            const std::wstring args = L"\"" + clip_path + L"\"";
            const HINSTANCE r = ShellExecuteW(nullptr, L"open", exe_path, args.c_str(), nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<intptr_t>(r) > 32) return;
        }
        ShellExecuteW(nullptr, L"open", clip_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    static void reveal_file_in_explorer(const std::wstring& file_path, const std::wstring& fallback_dir) noexcept {
        if (!file_path.empty()) {
            const std::wstring args = L"/select,\"" + file_path + L"\"";
            const HINSTANCE r = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<intptr_t>(r) > 32) return;
        }
        if (!fallback_dir.empty()) {
            ShellExecuteW(nullptr, L"open", fallback_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    bool create_named_checkpoint(const wchar_t* label) {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return false;
        flush_dirty_tiles_on_ui_thread();
        std::string doc_id;
        std::wstring doc_path;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            doc_id   = active_doc_id_;
            doc_path = active_doc_path_;
        }
        if (doc_id.empty() || doc_path.empty() || GetFileAttributesW(doc_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return false;
        }
        std::string reason = "action";
        if (label && label[0]) {
            char u8[160]{};
            const int n = WideCharToMultiByte(CP_UTF8, 0, label, -1, u8, sizeof(u8) - 1, nullptr, nullptr);
            if (n > 1) reason = std::string("action:") + u8;
        }
        BgTask task{};
        task.kind          = BgTask::Kind::SnapshotCheckpoint;
        task.doc_id        = doc_id;
        task.original_path = doc_path;
        task.source_clip   = doc_path;
        task.reason        = std::move(reason);
        enqueue_bg_task(std::move(task));
        return true;
    }

    void open_history_browser(HWND owner_hwnd = nullptr) {
        if (!is_ready()) {
            CspModalDialogDesc dlg{};
            dlg.title   = L"Time-Travel History";
            dlg.heading = L"History Store Initializing";
            dlg.body    = L"Running File History store is not initialized yet. Open or save a .clip file first.";
            dlg.icon    = CspDialogIcon::Info;
            dlg.btn1    = L"OK";
            show_csp_modal_dialog(owner_hwnd, query_csp_theme(exe_base_), dlg);
            return;
        }
        show_history_browser_window(owner_hwnd);
    }

    // Trigger manual FIFO prune now
    HistoryPruneStats run_prune_now() {
        const uint64_t cap = static_cast<uint64_t>(budget_mb_.load(std::memory_order_relaxed)) * 1024ULL * 1024ULL;
        const uint32_t ret = retention_days_.load(std::memory_order_relaxed);
        return store_.prune_to_budget(cap, ret);
    }

private:
    struct OpenChunkInfo {
        std::wstring path;
        std::string  doc_id;
        bool         is_write           = false;
        bool         is_internal_backup = false;
        std::wstring atomic_guard_path;
    };

    struct OffscreenSpan {
        uintptr_t   beg         = 0;
        uintptr_t   end         = 0;
        const void* offscreen   = nullptr;
        std::string layer_uuid_hex;
        bool        is_mask     = false;
        uint32_t    tiles_x     = 0;
        uint32_t    tiles_y     = 0;
    };

    struct BgTask {
        enum class Kind : uint8_t { SnapshotCheckpoint, WriteTileCommit, Prune };
        Kind                          kind = Kind::WriteTileCommit;
        std::string                   doc_id;
        std::wstring                  original_path;
        std::wstring                  source_clip;
        std::string                   reason;
        int64_t                       checkpoint_id = 0;
        int32_t                       op_kind       = 2;
        bool                          is_structural = false;
        std::vector<JournalTileInput> tiles;
    };

    // Pure-POD SEH helpers (zero C++ unwind objects inside __try!)
    static bool read_u64_seh(const void* addr, uint64_t& out) noexcept {
        out = 0;
        if (!addr || reinterpret_cast<uintptr_t>(addr) < 0x10000ULL) return false;
        __try {
            out = *reinterpret_cast<const uint64_t*>(addr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = 0;
            return false;
        }
    }

    struct RawLayerEntry {
        uint8_t        uuid16[16]{};
        const uint8_t* render_os = nullptr;
        uintptr_t      render_beg = 0, render_end = 0;
        uint32_t       render_tx = 0, render_ty = 0;
        const uint8_t* mask_os = nullptr;
        uintptr_t      mask_beg = 0, mask_end = 0;
        uint32_t       mask_tx = 0, mask_ty = 0;
    };

    static bool read_mipmap_offscreen_pod_seh(
        const uint8_t* mipmap,
        const uint8_t*& out_os,
        uintptr_t& out_beg,
        uintptr_t& out_end,
        uint32_t& out_tx,
        uint32_t& out_ty
    ) noexcept {
        out_os = nullptr; out_beg = out_end = 0; out_tx = out_ty = 0;
        if (!mipmap || reinterpret_cast<uintptr_t>(mipmap) < 0x10000ULL) return false;
        __try {
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
            if (!beg || end <= beg || reinterpret_cast<uintptr_t>(beg) < 0x10000ULL) return false;
            const auto* lvl = reinterpret_cast<const uint8_t*>(beg[0].ptr);
            if (!lvl || reinterpret_cast<uintptr_t>(lvl) < 0x10000ULL) return false;
            const auto* os = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
            if (!os || reinterpret_cast<uintptr_t>(os) < 0x10000ULL) return false;
            const uintptr_t b0 = *reinterpret_cast<const uintptr_t*>(os + 0x100);
            const uintptr_t b1 = *reinterpret_cast<const uintptr_t*>(os + 0x108);
            if (b0 < 0x10000ULL || b1 <= b0 || ((b1 - b0) % 0x48u) != 0) return false;
            out_os  = os;
            out_beg = b0;
            out_end = b1;
            out_tx  = *reinterpret_cast<const uint32_t*>(os + 0x90);
            out_ty  = *reinterpret_cast<const uint32_t*>(os + 0x94);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_os = nullptr; out_beg = out_end = 0;
            return false;
        }
    }

    static bool read_layer_info_pod_seh(const uint8_t* layer, RawLayerEntry& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            std::memcpy(out.uuid16, layer + g_csp_structs.pwlayer_uuid_lo, 16);
            const auto* ren_mip = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
            if (ren_mip) {
                read_mipmap_offscreen_pod_seh(ren_mip, out.render_os, out.render_beg, out.render_end, out.render_tx, out.render_ty);
            }
            const auto* msk_obj = *reinterpret_cast<const uint8_t* const*>(layer + 0x98);
            if (msk_obj && reinterpret_cast<uintptr_t>(msk_obj) >= 0x10000ULL) {
                const auto* msk_mip = *reinterpret_cast<const uint8_t* const*>(msk_obj + 0xB8);
                if (msk_mip) {
                    read_mipmap_offscreen_pod_seh(msk_mip, out.mask_os, out.mask_beg, out.mask_end, out.mask_tx, out.mask_ty);
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static bool get_layer_parent_pod_seh(const uint8_t* layer, const uint8_t*& out_parent) noexcept {
        out_parent = nullptr;
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            const auto* pn = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_ctrl);
            if (!pn || reinterpret_cast<uintptr_t>(pn) < 0x10000ULL) return false;
            if (*reinterpret_cast<const int32_t*>(pn + 0x08) <= 0) return false;
            const auto* px = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_px);
            if (!px || reinterpret_cast<uintptr_t>(px) < 0x10000ULL) return false;
            out_parent = px;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_parent = nullptr;
            return false;
        }
    }

    static bool get_layer_children_pod_seh(const uint8_t* layer, const BoostSharedPtr*& out_beg, ptrdiff_t& out_cnt) noexcept {
        out_beg = nullptr; out_cnt = 0;
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            const auto* b = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
            const auto* e = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
            if (!b || e <= b || reinterpret_cast<uintptr_t>(b) < 0x10000ULL) return false;
            const ptrdiff_t n = e - b;
            if (n <= 0 || n > 4096) return false;
            out_beg = b;
            out_cnt = n;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_beg = nullptr; out_cnt = 0;
            return false;
        }
    }

    static bool read_child_ptr_seh(const BoostSharedPtr* beg, ptrdiff_t idx, const uint8_t*& out_child) noexcept {
        out_child = nullptr;
        __try {
            const auto* p = reinterpret_cast<const uint8_t*>(beg[idx].ptr);
            if (!p || reinterpret_cast<uintptr_t>(p) < 0x10000ULL) return false;
            out_child = p;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_child = nullptr;
            return false;
        }
    }

    static std::string uuid16_to_ascii_hex(const uint8_t u[16]) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string s;
        s.reserve(32);
        for (int i = 0; i < 16; ++i) {
            s.push_back(kHex[(u[i] >> 4) & 0xFu]);
            s.push_back(kHex[u[i] & 0xFu]);
        }
        return s;
    }

    void walk_layers_collect(const uint8_t* node, int depth, std::vector<OffscreenSpan>& spans, uint64_t& topo_hash, uint32_t& layer_count) {
        if (!node || depth > 24 || layer_count > 4096) return;
        ++layer_count;

        RawLayerEntry raw{};
        if (read_layer_info_pod_seh(node, raw)) {
            uint64_t u0 = 0, u1 = 0;
            std::memcpy(&u0, raw.uuid16, 8);
            std::memcpy(&u1, raw.uuid16 + 8, 8);
            topo_hash ^= (u0 * 0x9E3779B97F4A7C15ULL) ^ (u1 * 0xBF58476D1CE4E5B9ULL) ^ (static_cast<uint64_t>(depth) << 48);

            if (u0 != 0 || u1 != 0) {
                const std::string hex = uuid16_to_ascii_hex(raw.uuid16);
                if (raw.render_os && raw.render_beg < raw.render_end) {
                    spans.push_back({ raw.render_beg, raw.render_end, raw.render_os, hex, false, raw.render_tx, raw.render_ty });
                }
                if (raw.mask_os && raw.mask_beg < raw.mask_end) {
                    spans.push_back({ raw.mask_beg, raw.mask_end, raw.mask_os, hex, true, raw.mask_tx, raw.mask_ty });
                }
            }
        }

        const BoostSharedPtr* beg = nullptr;
        ptrdiff_t cnt = 0;
        if (!get_layer_children_pod_seh(node, beg, cnt)) return;
        for (ptrdiff_t i = 0; i < cnt; ++i) {
            const uint8_t* ch = nullptr;
            if (read_child_ptr_seh(beg, i, ch) && ch) {
                walk_layers_collect(ch, depth + 1, spans, topo_hash, layer_count);
            }
        }
    }

    void index_layer_tree_from_any_layer(const uint8_t* layer) {
        const uint8_t* root = layer;
        for (int i = 0; i < 24; ++i) {
            const uint8_t* par = nullptr;
            if (!get_layer_parent_pod_seh(root, par) || !par) break;
            root = par;
        }
        std::vector<OffscreenSpan> spans;
        spans.reserve(128);
        uint64_t topo_hash = 0;
        uint32_t layer_count = 0;
        walk_layers_collect(root, 0, spans, topo_hash, layer_count);
        std::sort(spans.begin(), spans.end(), [](const OffscreenSpan& a, const OffscreenSpan& b) {
            return a.beg < b.beg;
        });

        std::lock_guard<std::mutex> lk(state_mtx_);
        if (last_topo_hash_ != 0 && (last_topo_hash_ != topo_hash || last_layer_count_ != layer_count)) {
            structural_dirty_.store(true, std::memory_order_relaxed);
        }
        last_topo_hash_   = topo_hash;
        last_layer_count_ = layer_count;
        offscreen_spans_  = std::move(spans);
    }

    struct RawTileSnapshotPod {
        uint32_t raw_len  = 0;
        uint32_t width    = 0;
        uint32_t height   = 0;
        uint32_t flags    = 0;
        void*    handle   = nullptr;
        bool     is_empty = true;
    };

    bool read_tile_header_pod_seh(const uint8_t* te, RawTileSnapshotPod& out) const noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!te || reinterpret_cast<uintptr_t>(te) < 0x10000ULL) return false;
        __try {
            out.raw_len = *reinterpret_cast<const uint32_t*>(te + 0x08);
            out.width   = *reinterpret_cast<const uint32_t*>(te + 0x0C);
            out.height  = *reinterpret_cast<const uint32_t*>(te + 0x10);
            out.flags   = *reinterpret_cast<const uint32_t*>(te + 0x14);
            out.handle  = *reinterpret_cast<void* const*>(te + 0x38);
            out.is_empty = ((out.flags & 0x10000000u) != 0) || (out.handle == nullptr);
            return out.width > 0 && out.width <= 1024 && out.height > 0 && out.height <= 1024 && out.raw_len <= (4u << 20);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    bool copy_tile_pixels_seh(void* handle, uint8_t* dst, uint32_t len) const noexcept {
        if (!handle || !dst || len == 0 || !fn_tile_lock_ || !fn_tile_unlock_) return false;
        __try {
            uint8_t* src = fn_tile_lock_(handle, 0);
            if (!src) return false;
            std::memcpy(dst, src, len);
            fn_tile_unlock_(handle);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Drain dirty tile ring on UI thread after debounce -> snapshot raw pixels -> enqueue to background WAL writer!
    void flush_dirty_tiles_on_ui_thread() {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return;

        // If mouse/pen button is currently down, defer slightly so we never snap mid-stroke
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh) SetTimer(mh, kTimerDebounce, 250, nullptr);
            return;
        }

        // Drain unique dirty PWVOffscreenBlock* pointers
        std::unordered_set<uintptr_t> unique_tes;
        uint32_t r = dirty_read_idx_.load(std::memory_order_relaxed);
        const uint32_t w = dirty_write_idx_.load(std::memory_order_acquire);
        if (w - r > kDirtyRingSize) r = w - kDirtyRingSize;
        while (r != w) {
            void* p = dirty_ring_[r & (kDirtyRingSize - 1u)].exchange(nullptr, std::memory_order_acq_rel);
            if (p) unique_tes.insert(reinterpret_cast<uintptr_t>(p));
            ++r;
        }
        dirty_read_idx_.store(w, std::memory_order_release);

        if (unique_tes.empty()) return;

        std::string doc_id;
        int64_t cp_id = 0;
        std::vector<OffscreenSpan> spans;
        std::unordered_map<std::string, std::pair<std::string, std::string>> uuid_to_ext;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            doc_id = active_doc_id_;
            auto cit = doc_latest_cp_.find(doc_id);
            if (cit != doc_latest_cp_.end()) cp_id = cit->second;
            spans = offscreen_spans_;
            auto mit = doc_layer_ext_map_.find(doc_id);
            if (mit != doc_layer_ext_map_.end()) uuid_to_ext = mit->second;
        }
        if (doc_id.empty() || cp_id <= 0 || spans.empty() || uuid_to_ext.empty()) return;

        std::vector<JournalTileInput> snap_tiles;
        snap_tiles.reserve(std::min<size_t>(unique_tes.size(), 512));

        for (uintptr_t te_addr : unique_tes) {
            // Binary search OffscreenSpan containing te_addr
            auto it = std::upper_bound(spans.begin(), spans.end(), te_addr, [](uintptr_t val, const OffscreenSpan& s) {
                return val < s.beg;
            });
            if (it == spans.begin()) continue;
            --it;
            if (te_addr < it->beg || te_addr >= it->end || ((te_addr - it->beg) % 0x48u) != 0) continue;

            auto ext_it = uuid_to_ext.find(it->layer_uuid_hex);
            if (ext_it == uuid_to_ext.end()) continue;
            const std::string& ext_id = it->is_mask ? ext_it->second.second : ext_it->second.first;
            if (ext_id.size() != 40u) continue;

            RawTileSnapshotPod hdr{};
            if (!read_tile_header_pod_seh(reinterpret_cast<const uint8_t*>(te_addr), hdr)) continue;

            JournalTileInput jti{};
            jti.external_id = ext_id;
            jti.tile_index  = static_cast<uint32_t>((te_addr - it->beg) / 0x48u);
            jti.width       = hdr.width;
            jti.height      = hdr.height;
            jti.raw_len     = hdr.raw_len;
            jti.is_empty    = hdr.is_empty;

            if (!hdr.is_empty && hdr.raw_len > 0) {
                jti.raw_pixels.resize(hdr.raw_len);
                if (!copy_tile_pixels_seh(hdr.handle, jti.raw_pixels.data(), hdr.raw_len)) {
                    continue;
                }
            }
            snap_tiles.push_back(std::move(jti));
            if (snap_tiles.size() >= 512) break; // bound single UI flush burst
        }

        if (snap_tiles.empty()) return;

        BgTask task{};
        task.kind          = BgTask::Kind::WriteTileCommit;
        task.doc_id        = doc_id;
        task.checkpoint_id = cp_id;
        task.op_kind       = pending_op_kind_.load(std::memory_order_relaxed);
        task.is_structural = structural_dirty_.load(std::memory_order_relaxed);
        task.tiles         = std::move(snap_tiles);
        enqueue_bg_task(std::move(task));
    }

    // Background worker thread (THREAD_PRIORITY_BELOW_NORMAL): zero impact on CSP drawing!
    void enqueue_bg_task(BgTask&& t) {
        {
            std::lock_guard<std::mutex> lk(bg_mtx_);
            if (bg_queue_.size() > 64) return;
            bg_queue_.push_back(std::move(t));
        }
        if (wake_event_) SetEvent(wake_event_);
    }

    static DWORD WINAPI worker_proc(LPVOID param) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        auto* self = reinterpret_cast<RunningFileHistoryEngine*>(param);
        self->worker_loop();
        return 0;
    }

    void worker_loop() {
        uint64_t last_prune_ms = GetTickCount64();
        uint64_t last_hb_ms    = GetTickCount64();

        while (!stop_worker_.load(std::memory_order_acquire)) {
            if (wake_event_) WaitForSingleObject(wake_event_, 5000);

            for (;;) {
                BgTask task{};
                {
                    std::lock_guard<std::mutex> lk(bg_mtx_);
                    if (bg_queue_.empty()) break;
                    task = std::move(bg_queue_.front());
                    bg_queue_.pop_front();
                }
                process_bg_task(task);
            }

            const uint64_t now = GetTickCount64();
            if (now - last_hb_ms >= 30000ULL) {
                store_.touch_heartbeat();
                last_hb_ms = now;
            }
            if (now - last_prune_ms >= 120000ULL) {
                const uint64_t cap = static_cast<uint64_t>(budget_mb_.load(std::memory_order_relaxed)) * 1024ULL * 1024ULL;
                store_.prune_to_budget(cap, retention_days_.load(std::memory_order_relaxed));
                if (stats_) {
                    stats_->history_disk_bytes.store(store_.measure_total_bytes(), std::memory_order_relaxed);
                }
                last_prune_ms = now;
            }
        }
    }

    void process_bg_task(const BgTask& task) {
        if (task.kind == BgTask::Kind::SnapshotCheckpoint) {
            const std::wstring doc_dir = store_.checkpoints_dir() + L"\\" + utf8_to_wide(task.doc_id);
            history_util::ensure_directory_recursive(doc_dir);

            const int64_t now = history_util::utc_now_epoch_sec();
            wchar_t fname[96]{};
            std::swprintf(fname, 96, L"%lld_%u.clip", static_cast<long long>(now), static_cast<unsigned>(GetTickCount()));
            const std::wstring dst_cp = doc_dir + L"\\" + fname;

            if (!CopyFileW(task.source_clip.c_str(), dst_cp.c_str(), FALSE)) return;

            const int64_t src_mtime = history_util::file_mtime_epoch_sec(task.original_path);
            const int64_t cp_id = store_.register_checkpoint(task.doc_id, task.original_path, dst_cp, task.reason, src_mtime);
            if (cp_id > 0) {
                // Extract (LayerUuid -> render ExternalID, mask ExternalID) from the checkpoint's CHNKSQLi!
                auto maps = extract_layer_external_ids_from_clip(dst_cp);
                std::unordered_map<std::string, std::pair<std::string, std::string>> m;
                for (auto& r : maps) {
                    m[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
                }
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    doc_latest_cp_[task.doc_id] = cp_id;
                    if (!m.empty()) doc_layer_ext_map_[task.doc_id] = std::move(m);
                }
                if (stats_) {
                    stats_->history_checkpoints.fetch_add(1, std::memory_order_relaxed);
                    stats_->history_disk_bytes.store(store_.measure_total_bytes(), std::memory_order_relaxed);
                }
                // Keep store under budget after large checkpoints
                const uint64_t cap = static_cast<uint64_t>(budget_mb_.load(std::memory_order_relaxed)) * 1024ULL * 1024ULL;
                store_.prune_to_budget(cap, retention_days_.load(std::memory_order_relaxed));
            }
        } else if (task.kind == BgTask::Kind::WriteTileCommit) {
            uint64_t bytes_written = 0, dedup_hits = 0;
            const int64_t cid = store_.append_tile_commit(
                task.doc_id, task.checkpoint_id, task.op_kind, task.is_structural, task.tiles,
                &bytes_written, &dedup_hits
            );
            if (cid > 0 && stats_) {
                stats_->history_commits.fetch_add(1, std::memory_order_relaxed);
                stats_->history_tiles_journaled.fetch_add(static_cast<uint64_t>(task.tiles.size()), std::memory_order_relaxed);
                stats_->history_tiles_deduped.fetch_add(dedup_hits, std::memory_order_relaxed);
                stats_->history_bytes_written.fetch_add(bytes_written, std::memory_order_relaxed);
            }
        }
    }

    static bool ends_with_clip_ci(const std::wstring& s) noexcept {
        if (s.size() < 5) return false;
        const wchar_t* p = s.c_str() + (s.size() - 5);
        return (p[0] == L'.') &&
               (p[1] == L'c' || p[1] == L'C') &&
               (p[2] == L'l' || p[2] == L'L') &&
               (p[3] == L'i' || p[3] == L'I') &&
               (p[4] == L'p' || p[4] == L'P');
    }

    static bool contains_ci(const std::wstring& hay, const wchar_t* needle) noexcept {
        if (!needle || !*needle) return false;
        const size_t nl = std::wcslen(needle);
        if (hay.size() < nl) return false;
        for (size_t i = 0; i + nl <= hay.size(); ++i) {
            bool eq = true;
            for (size_t j = 0; j < nl; ++j) {
                wchar_t a = hay[i + j], b = needle[j];
                if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + 32);
                if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + 32);
                if (a != b) { eq = false; break; }
            }
            if (eq) return true;
        }
        return false;
    }

    static bool is_internal_csp_backup_path(const std::wstring& path) noexcept {
        return contains_ci(path, L"\\RecoveryBackup\\") ||
               contains_ci(path, L"\\InitialBackup\\") ||
               contains_ci(path, L"\\DocumentBackup\\");
    }

    static bool is_inside_dir_ci(const std::wstring& path, const std::wstring& dir) noexcept {
        if (dir.empty() || path.size() < dir.size()) return false;
        for (size_t i = 0; i < dir.size(); ++i) {
            wchar_t a = path[i], b = dir[i];
            if (a == L'/') a = L'\\';
            if (b == L'/') b = L'\\';
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + 32);
            if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + 32);
            if (a != b) return false;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Hidden UI-thread Message Window (Debounce Timer + Crash Recovery Check)
    // ------------------------------------------------------------------------
    void ensure_msg_window_on_ui_thread() noexcept {
        HWND cur = msg_hwnd_.load(std::memory_order_acquire);
        if (cur && IsWindow(cur)) return;
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboHistoryMsgWnd_%p",
                          reinterpret_cast<const void*>(&RunningFileHistoryEngine::msg_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &RunningFileHistoryEngine::msg_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        HWND h = CreateWindowExW(0, kCls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
        if (h) msg_hwnd_.store(h, std::memory_order_release);
    }

    static LRESULT CALLBACK msg_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<RunningFileHistoryEngine*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && msg == WM_TIMER) {
            if (wp == kTimerDebounce) {
                KillTimer(hwnd, kTimerDebounce);
                self->flush_dirty_tiles_on_ui_thread();
                return 0;
            }
            if (wp == kTimerCrashChk) {
                KillTimer(hwnd, kTimerCrashChk);
                self->check_and_prompt_crash_recovery();
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void check_and_prompt_crash_recovery() {
        if (!is_ready() || !crash_prompt_.load(std::memory_order_relaxed)) return;
        auto items = store_.find_unclean_crash_recoveries();
        if (items.empty()) return;

        std::wstring msg = L"CSP-Turbo detected unsaved work from an unclean exit:\n";
        for (size_t i = 0; i < std::min<size_t>(items.size(), 5); ++i) {
            msg += L"\n  \x2022  " + items[i].display_name;
            if (!items[i].atomic_backup_path.empty()) {
                msg += L"  (pre-Ctrl+S atomic guard backup)";
            } else {
                msg += L"  (" + std::to_wstring(items[i].commits_after_save) + L" journaled edits)";
            }
        }
        msg += L"\n\nRecover into safe *_recovered.clip copies now? Your original .clip files are never overwritten.";

        CspModalDialogDesc dlg{};
        dlg.title   = L"CSP-Turbo Crash Recovery";
        dlg.heading = L"Unsaved Work Detected";
        dlg.body    = msg;
        dlg.icon    = CspDialogIcon::Warning;
        dlg.btn1    = L"Recover & Open in CSP";
        dlg.btn2    = L"Browse History";
        dlg.btn3    = L"Dismiss";
        const int ans = show_csp_modal_dialog(GetActiveWindow(), query_csp_theme(exe_base_), dlg);
        if (ans == 1) {
            std::vector<std::wstring> recovered_paths;
            for (const auto& it : items) {
                const int64_t now = history_util::utc_now_epoch_sec();
                const std::wstring base = history_util::strip_extension(it.display_name.empty() ? L"document" : it.display_name);
                const std::wstring out_clip = store_.recovered_dir() + L"\\" + base + L"_recovered_" + std::to_wstring(now) + L".clip";
                std::string err;
                bool ok = false;
                if (!it.atomic_backup_path.empty()) {
                    ok = (CopyFileW(it.atomic_backup_path.c_str(), out_clip.c_str(), FALSE) != 0);
                    if (ok) DeleteFileW(it.atomic_backup_path.c_str());
                } else {
                    ok = store_.reconstruct_snapshot_to_clip(it.doc_id, it.latest_commit_id, it.latest_checkpoint_id, out_clip, err);
                }
                if (ok) {
                    recovered_paths.push_back(out_clip);
                    if (stats_) stats_->history_recoveries.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (const auto& rp : recovered_paths) {
                open_clip_directly_in_csp(rp);
            }
        } else if (ans == 2) {
            // User chose to browse history -> clear stale pre_save guards and open Time-Travel History palette
            for (const auto& it : items) {
                if (!it.atomic_backup_path.empty()) DeleteFileW(it.atomic_backup_path.c_str());
            }
            show_history_browser_window(GetActiveWindow());
        } else {
            // Dismiss -> clear stale pre_save guards so we don't nag on next launch
            for (const auto& it : items) {
                if (!it.atomic_backup_path.empty()) DeleteFileW(it.atomic_backup_path.c_str());
            }
        }
    }

    // ------------------------------------------------------------------------
    // Native CSP Dockable Time-Travel History Browser (100% Double-Buffered)
    // Zero Win32 LISTBOX or bright OS scrollbars; embeds cleanly inside CSP's
    // native PWDockWindow (or frameless CSP-styled floating fallback).
    // ------------------------------------------------------------------------
    struct PreviewCacheEntry {
        int64_t  checkpoint_id = 0;
        HBITMAP  bmp           = nullptr;
        int      w             = 0;
        int      h             = 0;
        int      orig_w        = 0;
        int      orig_h        = 0;
        bool     attempted     = false;
        uint64_t lru_seq       = 0;
    };

    struct BrowserState {
        RunningFileHistoryEngine*        engine       = nullptr;
        CspThemePalette                  theme{};
        std::vector<HistoryDocSummary>   docs;
        std::vector<HistorySnapshotItem> snaps;
        std::vector<HistoryTimelineRow>  rows;
        int                              crash_count  = 0;
        int                              total_rows_h = 0;
        int64_t                          now_epoch    = 0;
        double                           used_mb      = 0.0;
        uint32_t                         cap_mb       = 2048;
        std::wstring                     toast_text;
        int                              sel_doc      = -1;
        int                              sel_snap     = -1;
        int                              hover_doc    = -1;
        int                              hover_snap   = -1;
        int                              hover_btn    = -1; // 0=Recover, 1=OpenFolder, 2=Prune, 3=Refresh
        int                              hover_sb     = -1; // 0=docs, 1=snaps
        int                              scroll_doc   = 0;
        int                              scroll_snap  = 0;
        int                              active_pane  = 1;  // 0=docs, 1=snaps
        int                              drag_sb_pane = -1;
        int                              drag_sb_off  = 0;
        HFONT                            font         = nullptr;
        HFONT                            font_bold    = nullptr;
        HFONT                            font_small   = nullptr;
        HFONT                            font_badge   = nullptr;
        // Persistent double buffer (zero allocation/flicker on resize or scroll!)
        HDC                              bb_dc        = nullptr;
        HBITMAP                          bb_bmp       = nullptr;
        HGDIOBJ                          bb_old       = nullptr;
        int                              bb_w         = 0;
        int                              bb_h         = 0;
        int                              last_wm_w    = -1;
        int                              last_wm_h    = -1;
        // Floating snapshot hover preview card + LRU decoded thumbnail cache
        HWND                             preview_hwnd     = nullptr;
        int                              preview_snap_idx = -1;
        uint64_t                         preview_lru_seq  = 0;
        std::vector<PreviewCacheEntry>   preview_cache;
    };

    static void clear_preview_cache(BrowserState* st) noexcept {
        if (!st) return;
        for (auto& e : st->preview_cache) {
            if (e.bmp) { DeleteObject(e.bmp); e.bmp = nullptr; }
        }
        st->preview_cache.clear();
    }

    static bool decode_png_to_pbgra_dib(
        const uint8_t* png_bytes,
        size_t         png_len,
        int            max_w,
        int            max_h,
        HBITMAP&       out_bmp,
        int&           out_w,
        int&           out_h,
        int&           out_orig_w,
        int&           out_orig_h
    ) noexcept {
        out_bmp = nullptr;
        out_w = out_h = out_orig_w = out_orig_h = 0;
        if (!png_bytes || png_len < 16 || max_w <= 0 || max_h <= 0) return false;

        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool need_uninit = SUCCEEDED(hr_com);

        IWICImagingFactory*    factory = nullptr;
        IWICStream*            stream  = nullptr;
        IWICBitmapDecoder*     decoder = nullptr;
        IWICBitmapFrameDecode* frame   = nullptr;
        IWICBitmapScaler*      scaler  = nullptr;
        IWICFormatConverter*   conv    = nullptr;
        bool ok = false;

        do {
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_IWICImagingFactory, reinterpret_cast<void**>(&factory))) || !factory) break;
            if (FAILED(factory->CreateStream(&stream)) || !stream) break;
            if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png_bytes), static_cast<DWORD>(png_len)))) break;
            if (FAILED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) break;
            if (FAILED(decoder->GetFrame(0, &frame)) || !frame) break;

            UINT ow = 0, oh = 0;
            if (FAILED(frame->GetSize(&ow, &oh)) || ow == 0 || oh == 0) break;
            out_orig_w = static_cast<int>(ow);
            out_orig_h = static_cast<int>(oh);

            // Preserve aspect ratio within max_w x max_h
            double scale = 1.0;
            if (static_cast<int>(ow) > max_w || static_cast<int>(oh) > max_h) {
                const double sx = static_cast<double>(max_w) / static_cast<double>(ow);
                const double sy = static_cast<double>(max_h) / static_cast<double>(oh);
                scale = std::min(sx, sy);
            }
            const int tw = std::max(1, static_cast<int>(static_cast<double>(ow) * scale + 0.5));
            const int th = std::max(1, static_cast<int>(static_cast<double>(oh) * scale + 0.5));

            IWICBitmapSource* src = frame;
            if (tw != static_cast<int>(ow) || th != static_cast<int>(oh)) {
                if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                    SUCCEEDED(scaler->Initialize(frame, static_cast<UINT>(tw), static_cast<UINT>(th), WICBitmapInterpolationModeFant))) {
                    src = scaler;
                }
            }

            if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) break;
            if (FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) break;

            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth       = tw;
            bmi.bmiHeader.biHeight      = -th; // top-down DIB
            bmi.bmiHeader.biPlanes      = 1;
            bmi.bmiHeader.biBitCount    = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bmp || !bits) {
                if (bmp) DeleteObject(bmp);
                break;
            }
            const UINT stride = static_cast<UINT>(tw) * 4u;
            const UINT buf_sz = stride * static_cast<UINT>(th);
            if (FAILED(conv->CopyPixels(nullptr, stride, buf_sz, reinterpret_cast<BYTE*>(bits)))) {
                DeleteObject(bmp);
                break;
            }
            out_bmp = bmp;
            out_w   = tw;
            out_h   = th;
            ok      = true;
        } while (false);

        if (conv)    conv->Release();
        if (scaler)  scaler->Release();
        if (frame)   frame->Release();
        if (decoder) decoder->Release();
        if (stream)  stream->Release();
        if (factory) factory->Release();
        if (need_uninit) CoUninitialize();
        return ok;
    }

    static const PreviewCacheEntry* get_or_load_preview(BrowserState* st, int64_t cp_id) noexcept {
        if (!st || !st->engine || cp_id <= 0) return nullptr;
        for (auto& e : st->preview_cache) {
            if (e.checkpoint_id == cp_id) {
                e.lru_seq = ++st->preview_lru_seq;
                return &e;
            }
        }
        // Evict least-recently-used entry if cache exceeds 24 thumbnails
        if (st->preview_cache.size() >= 24u) {
            size_t lru_i = 0;
            for (size_t i = 1; i < st->preview_cache.size(); ++i) {
                if (st->preview_cache[i].lru_seq < st->preview_cache[lru_i].lru_seq) lru_i = i;
            }
            if (st->preview_cache[lru_i].bmp) DeleteObject(st->preview_cache[lru_i].bmp);
            st->preview_cache.erase(st->preview_cache.begin() + static_cast<ptrdiff_t>(lru_i));
        }

        PreviewCacheEntry entry{};
        entry.checkpoint_id = cp_id;
        entry.attempted     = true;
        entry.lru_seq       = ++st->preview_lru_seq;

        std::vector<uint8_t> png;
        if (st->engine->store_.extract_checkpoint_preview_png(cp_id, png)) {
            decode_png_to_pbgra_dib(png.data(), png.size(), 248, 172,
                                    entry.bmp, entry.w, entry.h, entry.orig_w, entry.orig_h);
        }
        st->preview_cache.push_back(entry);
        return &st->preview_cache.back();
    }

    static void hide_snapshot_preview(BrowserState* st) noexcept {
        if (!st) return;
        st->preview_snap_idx = -1;
        if (st->preview_hwnd && IsWindow(st->preview_hwnd) && IsWindowVisible(st->preview_hwnd)) {
            ShowWindow(st->preview_hwnd, SW_HIDE);
        }
    }

    static LRESULT CALLBACK preview_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* st = reinterpret_cast<BrowserState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT cr{};
            GetClientRect(hwnd, &cr);
            const int cw = std::max(1, static_cast<int>(cr.right - cr.left));
            const int ch = std::max(1, static_cast<int>(cr.bottom - cr.top));

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP mbmp = CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ mold = SelectObject(mem, mbmp);

            auto fill_r = [&](const RECT& r, COLORREF c) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                HBRUSH br = CreateSolidBrush(c);
                FillRect(mem, &r, br);
                DeleteObject(br);
            };
            auto frame_r = [&](const RECT& r, COLORREF c) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                HBRUSH br = CreateSolidBrush(c);
                FrameRect(mem, &r, br);
                DeleteObject(br);
            };

            SetBkMode(mem, TRANSPARENT);
            fill_r(RECT{ 0, 0, cw, ch }, st->theme.header_bg);
            frame_r(RECT{ 0, 0, cw, ch }, st->theme.accent_bdr);

            RECT img_box{ 10, 10, cw - 10, 182 };
            const COLORREF ck1 = st->theme.is_dark ? RGB(0x2A, 0x2A, 0x2A) : RGB(0xE8, 0xE8, 0xE8);
            const COLORREF ck2 = st->theme.is_dark ? RGB(0x34, 0x34, 0x34) : RGB(0xD4, 0xD4, 0xD4);
            fill_r(img_box, ck1);
            // Subtle 8px transparency checkerboard inside preview viewport
            {
                const int sv = SaveDC(mem);
                IntersectClipRect(mem, img_box.left, img_box.top, img_box.right, img_box.bottom);
                HBRUSH br2 = CreateSolidBrush(ck2);
                for (int y = img_box.top; y < img_box.bottom; y += 8) {
                    const int row_off = (((y - img_box.top) / 8) & 1) ? 8 : 0;
                    for (int x = img_box.left + row_off; x < img_box.right; x += 16) {
                        RECT sq{ x, y, x + 8, y + 8 };
                        FillRect(mem, &sq, br2);
                    }
                }
                DeleteObject(br2);
                RestoreDC(mem, sv);
            }

            if (st->preview_snap_idx >= 0 && static_cast<size_t>(st->preview_snap_idx) < st->snaps.size()) {
                const auto& s = st->snaps[static_cast<size_t>(st->preview_snap_idx)];
                const PreviewCacheEntry* ce = get_or_load_preview(st, s.checkpoint_id);
                if (ce && ce->bmp && ce->w > 0 && ce->h > 0) {
                    const int dx = img_box.left + ((img_box.right - img_box.left) - ce->w) / 2;
                    const int dy = img_box.top  + ((img_box.bottom - img_box.top) - ce->h) / 2;
                    HDC idc = CreateCompatibleDC(hdc);
                    HGDIOBJ iold = SelectObject(idc, ce->bmp);
                    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
                    AlphaBlend(mem, dx, dy, ce->w, ce->h, idc, 0, 0, ce->w, ce->h, bf);
                    SelectObject(idc, iold);
                    DeleteDC(idc);
                } else {
                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.muted);
                    DrawTextW(mem, L"No embedded preview", -1, &img_box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }

                frame_r(img_box, st->theme.group_border);

                // Metadata footer: badge + label + timestamp + dimensions/delta note
                const wchar_t* tag = L"EDIT";
                COLORREF node_col = st->theme.accent;
                if (s.op_kind == 11)                    { tag = L"SAVE"; node_col = RGB(0x4E, 0xB8, 0x7A); }
                else if (s.op_kind == 10)               { tag = L"OPEN"; node_col = RGB(0x4E, 0xA8, 0xC8); }
                else if (s.is_checkpoint || s.op_kind == 12) { tag = L"AUTO"; node_col = RGB(0xD8, 0xA2, 0x4A); }
                else if (s.op_kind == 4)                { tag = L"UNDO"; node_col = RGB(0xA6, 0x78, 0xD8); }
                else if (s.op_kind == 3)                { tag = L"REDO"; node_col = RGB(0xA6, 0x78, 0xD8); }

                bool is_pre_crash = false;
                for (const auto& r : st->rows) {
                    if (!r.is_landmark && r.snap_index == st->preview_snap_idx) {
                        is_pre_crash = r.is_pre_crash;
                        break;
                    }
                }

                RECT bdg{ 10, 190, 52, 207 };
                fill_r(bdg, st->theme.subtab_bg);
                frame_r(bdg, node_col);
                SelectObject(mem, st->font_badge);
                SetTextColor(mem, node_col);
                DrawTextW(mem, tag, -1, &bdg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                std::wstring lbl = utf8_to_wide(s.label);
                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                RECT lr{ 58, 189, cw - 10, 208 };
                DrawTextW(mem, lbl.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                std::wstring sub1 = history_util::format_local_display_time(s.created_epoch);
                if (ce && ce->orig_w > 0 && ce->orig_h > 0) {
                    sub1 += L"  \x00B7  " + std::to_wstring(ce->orig_w) + L"\x00D7" + std::to_wstring(ce->orig_h);
                }
                SelectObject(mem, st->font_small);
                SetTextColor(mem, st->theme.muted);
                RECT sr1{ 10, 211, cw - 10, 227 };
                DrawTextW(mem, sub1.c_str(), -1, &sr1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                std::wstring sub2 = is_pre_crash
                    ? L"Last saved snapshot right before CSP crashed"
                    : (s.is_checkpoint
                        ? L"Full .clip checkpoint canvas preview"
                        : (L"Base checkpoint preview  \x00B7  +" + std::to_wstring(s.dirty_tiles) + L" delta tiles"));
                SetTextColor(mem, is_pre_crash ? (st->theme.is_dark ? RGB(0xF2, 0x7A, 0x7E) : RGB(0xB8, 0x26, 0x2B)) : st->theme.muted);
                RECT sr2{ 10, 227, cw - 10, 244 };
                DrawTextW(mem, sub2.c_str(), -1, &sr2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            } else {
                frame_r(img_box, st->theme.group_border);
            }

            BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, mold);
            DeleteObject(mbmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void show_snapshot_preview(HWND parent_hwnd, BrowserState* st, int snap_idx, int split_x, int list_top, int row_h) noexcept {
        if (!st || snap_idx < 0 || static_cast<size_t>(snap_idx) >= st->snaps.size()) {
            hide_snapshot_preview(st);
            return;
        }
        st->preview_snap_idx = snap_idx;
        // Pre-warm cache entry before showing window
        get_or_load_preview(st, st->snaps[static_cast<size_t>(snap_idx)].checkpoint_id);

        static bool s_reg = false;
        static wchar_t s_cls[64]{};
        if (!s_reg) {
            std::swprintf(s_cls, 64, L"CSPTurboSnapPreview_%p",
                          reinterpret_cast<const void*>(&RunningFileHistoryEngine::preview_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &RunningFileHistoryEngine::preview_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
            wc.lpszClassName = s_cls;
            RegisterClassExW(&wc);
            s_reg = true;
        }

        constexpr int kCardW = 268;
        constexpr int kCardH = 252;

        // Position beside hovered snapshot row (prefer left over Documents pane, else right of window, clamped to monitor!)
        int row_y = list_top + snap_idx * row_h - st->scroll_snap + row_h / 2;
        for (const auto& r : st->rows) {
            if (!r.is_landmark && r.snap_index == snap_idx) {
                row_y = list_top + r.y_top - st->scroll_snap + r.height / 2;
                break;
            }
        }
        POINT anchor{ split_x, row_y };
        ClientToScreen(parent_hwnd, &anchor);
        RECT parent_wr{};
        GetWindowRect(parent_hwnd, &parent_wr);

        HMONITOR hm = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, 1920, 1080 };
        if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;

        int px = anchor.x - kCardW - 10;
        if (px < work.left + 8) {
            px = parent_wr.right + 8;
        }
        if (px + kCardW > work.right - 8) {
            px = std::max<int>(work.left + 8, work.right - kCardW - 8);
        }
        int py = std::clamp<int>(anchor.y - kCardH / 2, work.top + 8, std::max<int>(work.top + 8, work.bottom - kCardH - 8));

        if (!st->preview_hwnd || !IsWindow(st->preview_hwnd)) {
            st->preview_hwnd = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                s_cls, L"",
                WS_POPUP,
                px, py, kCardW, kCardH,
                GetAncestor(parent_hwnd, GA_ROOT), nullptr, GetModuleHandleW(nullptr), st
            );
        }
        if (st->preview_hwnd) {
            apply_csp_window_chrome(st->preview_hwnd, st->theme);
            SetWindowPos(st->preview_hwnd, HWND_TOPMOST, px, py, kCardW, kCardH,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(st->preview_hwnd, nullptr, FALSE);
        }
    }

    static void ensure_browser_bb(HDC hdc, BrowserState* st, int w, int h) noexcept {
        if (!st || w <= 0 || h <= 0) return;
        // Grow-only in +256px chunks: eliminates bitmap alloc/free on every 1px resize step!
        if (st->bb_dc && st->bb_bmp && st->bb_w >= w && st->bb_h >= h) return;
        const int alloc_w = std::max(st->bb_w, std::max(256, (w + 255) & ~255));
        const int alloc_h = std::max(st->bb_h, std::max(256, (h + 255) & ~255));
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) DeleteObject(st->bb_bmp);
        if (!st->bb_dc) st->bb_dc = CreateCompatibleDC(hdc);
        st->bb_w   = alloc_w;
        st->bb_h   = alloc_h;
        st->bb_bmp = CreateCompatibleBitmap(hdc, st->bb_w, st->bb_h);
        st->bb_old = SelectObject(st->bb_dc, st->bb_bmp);
    }

    static void destroy_browser_bb(BrowserState* st) noexcept {
        if (!st) return;
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) { DeleteObject(st->bb_bmp); st->bb_bmp = nullptr; }
        if (st->bb_dc)  { DeleteDC(st->bb_dc);      st->bb_dc  = nullptr; }
        st->bb_old = nullptr;
        st->bb_w = st->bb_h = 0;
    }

    void configure_palette_host(uint8_t* exe_base) noexcept {
        CspNativePaletteHost::Descriptor d{};
        d.palette_key   = "palettekindcspturbohistory";
        d.palette_title = "Time-Travel History";
        d.wide_title    = L"Time-Travel History";
        d.evt_show_name = "windowshowcspturbohistorypalette";
        d.evt_bub_name  = "windowbubblecspturbohistorypalette";
        d.init_w        = 820;
        d.init_h        = 500;
        d.min_w         = 560;
        d.min_h         = 340;
        d.icon_glyph    = CspNativePaletteHost::IconGlyph::History;
        d.create_child  = &RunningFileHistoryEngine::create_browser_child;
        d.on_show_sync  = &RunningFileHistoryEngine::on_browser_show_sync;
        d.ctx           = this;
        palette_host_.configure(exe_base, d);
    }

    static HWND create_browser_child(HWND parent_hwnd, void* ctx) {
        auto* self = reinterpret_cast<RunningFileHistoryEngine*>(ctx);
        if (!self || !parent_hwnd) return nullptr;

        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboHistoryChild_%p",
                          reinterpret_cast<const void*>(&RunningFileHistoryEngine::browser_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.style         = CS_DBLCLKS;
            wc.lpfnWndProc   = &RunningFileHistoryEngine::browser_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }

        auto* st = new BrowserState();
        st->engine     = self;
        st->theme      = query_csp_theme(self->exe_base_);
        st->font       = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        st->font_bold  = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        st->font_small = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        st->font_badge = CreateFontW(-10, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        HWND h = CreateWindowExW(
            0, kCls, L"",
            WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0, 0, 820, 500,
            parent_hwnd, nullptr, GetModuleHandleW(nullptr), st
        );
        if (!h) {
            if (st->font)       DeleteObject(st->font);
            if (st->font_bold)  DeleteObject(st->font_bold);
            if (st->font_small) DeleteObject(st->font_small);
            if (st->font_badge) DeleteObject(st->font_badge);
            delete st;
        }
        return h;
    }

    static void on_browser_show_sync(HWND child_hwnd, void* /*ctx*/) {
        if (!child_hwnd || !IsWindow(child_hwnd)) return;
        auto* st = reinterpret_cast<BrowserState*>(GetWindowLongPtrW(child_hwnd, GWLP_USERDATA));
        if (st) {
            browser_reload_docs(st);
            InvalidateRect(child_hwnd, nullptr, FALSE);
        }
    }

    void show_history_browser_window(HWND owner_hwnd) {
        // Close any legacy standalone window from an older generation
        if (HWND stale = FindWindowW(nullptr, L"CSP-Turbo Time-Travel File History"); stale && IsWindow(stale)) {
            DestroyWindow(stale);
        }
        configure_palette_host(exe_base_);
        palette_host_.show_or_focus(owner_hwnd);
    }

    static void browser_reload_docs(BrowserState* st) {
        if (!st || !st->engine) return;
        const std::string prev_id =
            (st->sel_doc >= 0 && static_cast<size_t>(st->sel_doc) < st->docs.size())
                ? st->docs[static_cast<size_t>(st->sel_doc)].doc_id
                : std::string();
        st->docs    = st->engine->store_.list_documents();
        st->used_mb = static_cast<double>(st->engine->store_.measure_total_bytes()) / (1024.0 * 1024.0);
        st->cap_mb  = std::max<uint32_t>(1u, st->engine->budget_mb_.load(std::memory_order_relaxed));

        int found = -1;
        if (!prev_id.empty()) {
            for (size_t i = 0; i < st->docs.size(); ++i) {
                if (st->docs[i].doc_id == prev_id) { found = static_cast<int>(i); break; }
            }
        }
        if (!st->docs.empty()) {
            st->sel_doc = (found >= 0) ? found : 0;
            browser_reload_snaps(st);
        } else {
            st->snaps.clear();
            st->sel_doc = -1;
            st->sel_snap = -1;
            st->scroll_doc = 0;
            st->scroll_snap = 0;
        }
    }

    static void browser_reload_snaps(BrowserState* st) {
        hide_snapshot_preview(st);
        st->snaps.clear();
        st->rows.clear();
        st->crash_count  = 0;
        st->total_rows_h = 0;
        st->sel_snap     = -1;
        st->scroll_snap  = 0;
        if (st->sel_doc < 0 || static_cast<size_t>(st->sel_doc) >= st->docs.size()) return;
        st->now_epoch = history_util::utc_now_epoch_sec();
        st->snaps     = st->engine->store_.list_timeline_for_document(st->docs[static_cast<size_t>(st->sel_doc)].doc_id);
        const auto sessions = st->engine->store_.list_sessions(64);
        const auto crashes  = history_util::read_crash_trace_entries();
        st->rows = history_util::build_timeline_rows(st->snaps, sessions, crashes, st->now_epoch, &st->crash_count);
        if (!st->rows.empty()) {
            st->total_rows_h = st->rows.back().y_top + st->rows.back().height;
        }
        if (!st->snaps.empty()) st->sel_snap = 0;
    }

    static void browser_export_selected(HWND hwnd, BrowserState* st) {
        if (!st || !st->engine) return;
        if (st->sel_doc < 0 || static_cast<size_t>(st->sel_doc) >= st->docs.size() ||
            st->sel_snap < 0 || static_cast<size_t>(st->sel_snap) >= st->snaps.size()) {
            return;
        }
        const auto& doc  = st->docs[static_cast<size_t>(st->sel_doc)];
        const auto& snap = st->snaps[static_cast<size_t>(st->sel_snap)];
        const std::wstring base = history_util::strip_extension(doc.display_name.empty() ? L"document" : doc.display_name);
        const std::wstring out_p = st->engine->store_.recovered_dir() + L"\\" + base + L"_restored_" +
                                   std::to_wstring(snap.created_epoch) + L".clip";
        std::string err;
        if (st->engine->store_.reconstruct_snapshot_to_clip(doc.doc_id, snap.commit_id, snap.checkpoint_id, out_p, err)) {
            if (st->engine->stats_) st->engine->stats_->history_recoveries.fetch_add(1, std::memory_order_relaxed);
            st->toast_text = L"Restored verified .clip -> " + out_p;
            InvalidateRect(hwnd, nullptr, FALSE);

            CspModalDialogDesc dlg{};
            dlg.title    = L"Time-Travel History";
            dlg.heading  = L"Verified .clip Snapshot Restored";
            dlg.body     = L"Saved safely as a separate copy without overwriting your open file:";
            dlg.path_box = out_p;
            dlg.icon     = CspDialogIcon::Success;
            dlg.btn1     = L"Open in CSP";
            dlg.btn2     = L"Open Folder";
            dlg.btn3     = L"Close";
            const int choice = show_csp_modal_dialog(hwnd, st->theme, dlg);
            if (choice == 1) {
                st->toast_text = L"Opening restored .clip in Clip Studio Paint...";
                InvalidateRect(hwnd, nullptr, FALSE);
                open_clip_directly_in_csp(out_p);
            } else if (choice == 2) {
                reveal_file_in_explorer(out_p, st->engine->store_.recovered_dir());
            }
        } else {
            CspModalDialogDesc dlg{};
            dlg.title   = L"Time-Travel History";
            dlg.heading = L"Snapshot Restore Failed";
            dlg.body    = utf8_to_wide(err);
            dlg.icon    = CspDialogIcon::Error;
            dlg.btn1    = L"OK";
            show_csp_modal_dialog(hwnd, st->theme, dlg);
        }
    }

    static LRESULT CALLBACK browser_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kTopBarH = 38;
        static constexpr int kSubHdrH = 24;
        static constexpr int kDocRowH = 44;
        static constexpr int kSnpRowH = 36;
        static constexpr int kSbW     = 9;
        static constexpr int kFootH   = 52;
        static constexpr UINT_PTR kTimerPreviewHover = 701;

        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* st = reinterpret_cast<BrowserState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

        struct Layout {
            int  cw = 0, ch = 0;
            int  split_x = 240;
            RECT rc_topbar{};
            RECT rc_docs_hdr{}, rc_snaps_hdr{};
            RECT rc_docs{}, rc_snaps{};
            RECT rc_docs_sb{}, rc_snaps_sb{};
            RECT rc_footer{};
            RECT rc_btns[4]{}; // 0=Recover .clip, 1=Open Folder, 2=Prune, 3=Refresh
        };

        auto calc_layout = [&]() -> Layout {
            Layout L{};
            RECT cr{};
            GetClientRect(hwnd, &cr);
            L.cw = std::max(360, static_cast<int>(cr.right - cr.left));
            L.ch = std::max(240, static_cast<int>(cr.bottom - cr.top));
            L.split_x = std::clamp(static_cast<int>(L.cw * 0.34f), 190, 300);

            L.rc_topbar    = { 0, 0, L.cw, kTopBarH };
            const int body_top = kTopBarH;
            const int list_top = body_top + kSubHdrH;
            const int list_bot = std::max(list_top + 60, L.ch - kFootH);

            L.rc_docs_hdr  = { 0, body_top, L.split_x, list_top };
            L.rc_snaps_hdr = { L.split_x + 1, body_top, L.cw, list_top };
            L.rc_docs      = { 0, list_top, L.split_x, list_bot };
            L.rc_snaps     = { L.split_x + 1, list_top, L.cw, list_bot };
            L.rc_docs_sb   = { L.rc_docs.right - kSbW, L.rc_docs.top, L.rc_docs.right, L.rc_docs.bottom };
            L.rc_snaps_sb  = { L.rc_snaps.right - kSbW, L.rc_snaps.top, L.rc_snaps.right, L.rc_snaps.bottom };
            L.rc_footer    = { 0, list_bot, L.cw, L.ch };

            // Top-right utility buttons (Prune, Refresh)
            const int tby = (kTopBarH - 24) / 2;
            L.rc_btns[3] = { L.cw - 10 - 66, tby, L.cw - 10, tby + 24 };
            L.rc_btns[2] = { L.rc_btns[3].left - 6 - 58, tby, L.rc_btns[3].left - 6, tby + 24 };

            // Footer right-pinned action buttons (Open Folder, Recover .clip)
            const int fby = list_bot + (kFootH - 28) / 2;
            L.rc_btns[0] = { L.cw - 12 - 128, fby, L.cw - 12, fby + 28 };
            L.rc_btns[1] = { L.rc_btns[0].left - 8 - 104, fby, L.rc_btns[0].left - 8, fby + 28 };
            return L;
        };

        auto clamp_scroll = [&](int& sc, int total_h, const RECT& r) {
            const int view_h = std::max(1, static_cast<int>(r.bottom - r.top));
            const int max_sc = std::max(0, total_h - view_h);
            sc = std::clamp(sc, 0, max_sc);
        };

        auto thumb_rect = [&](const RECT& sb, int total_h, int sc, const RECT& list_r) -> RECT {
            const int view_h = std::max(1, static_cast<int>(list_r.bottom - list_r.top));
            if (total_h <= view_h) return RECT{ 0, 0, 0, 0 };
            const int trk_h  = std::max(1, static_cast<int>(sb.bottom - sb.top));
            const int th_h   = std::max(28, (trk_h * view_h) / total_h);
            const int max_sc = std::max(1, total_h - view_h);
            const int ty     = sb.top + ((trk_h - th_h) * std::clamp(sc, 0, max_sc)) / max_sc;
            return RECT{ sb.left + 2, ty + 2, sb.right - 2, ty + th_h - 2 };
        };

        auto hit_test_snap_at_y = [&](int client_y, const RECT& list_r) -> int {
            const int cy = client_y - static_cast<int>(list_r.top) + st->scroll_snap;
            if (cy < 0 || cy >= st->total_rows_h) return -1;
            for (const auto& r : st->rows) {
                if (cy >= r.y_top && cy < r.y_top + r.height) {
                    return r.is_landmark ? -1 : r.snap_index;
                }
            }
            return -1;
        };

        auto find_row_for_snap = [&](int snap_idx) -> const HistoryTimelineRow* {
            for (const auto& r : st->rows) {
                if (!r.is_landmark && r.snap_index == snap_idx) return &r;
            }
            return nullptr;
        };

        switch (msg) {
            case WM_CREATE:
                browser_reload_docs(st);
                return 0;
            case WM_SIZE: {
                KillTimer(hwnd, kTimerPreviewHover);
                hide_snapshot_preview(st);
                const int w = LOWORD(lp), h = HIWORD(lp);
                if (w > 0 && h > 0 && (w != st->last_wm_w || h != st->last_wm_h)) {
                    st->last_wm_w = w;
                    st->last_wm_h = h;
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                }
                return 0;
            }
            case WM_SHOWWINDOW:
                if (wp == FALSE) {
                    KillTimer(hwnd, kTimerPreviewHover);
                    hide_snapshot_preview(st);
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            case WM_TIMER:
                if (wp == kTimerPreviewHover) {
                    KillTimer(hwnd, kTimerPreviewHover);
                    if (st->hover_snap >= 0 && static_cast<size_t>(st->hover_snap) < st->snaps.size()) {
                        const Layout L = calc_layout();
                        show_snapshot_preview(hwnd, st, st->hover_snap, L.split_x, static_cast<int>(L.rc_snaps.top), kSnpRowH);
                    }
                    return 0;
                }
                break;
            case WM_ERASEBKGND:
                return 1;
            case WM_NCPAINT:
                return 0;
            case WM_NCCALCSIZE:
                return 0;
            case WM_NCHITTEST:
                return HTCLIENT;
            case WM_SETCURSOR: {
                LRESULT cur_res = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res)) {
                    return cur_res;
                }
                break;
            }
            case WM_MOUSEMOVE: {
                const Layout L = calc_layout();
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };

                if (st->drag_sb_pane == 0 || st->drag_sb_pane == 1) {
                    const bool is_doc = (st->drag_sb_pane == 0);
                    const RECT& sb = is_doc ? L.rc_docs_sb : L.rc_snaps_sb;
                    const RECT& lr = is_doc ? L.rc_docs : L.rc_snaps;
                    const int total_h = is_doc ? static_cast<int>(st->docs.size()) * kDocRowH : st->total_rows_h;
                    const int view_h  = std::max(1, static_cast<int>(lr.bottom - lr.top));
                    const int trk_h   = std::max(1, static_cast<int>(sb.bottom - sb.top));
                    const int th_h    = std::max(28, (trk_h * view_h) / std::max(1, total_h));
                    const int denom   = std::max(1, trk_h - th_h);
                    const int ny      = std::clamp<int>(my - static_cast<int>(sb.top) - st->drag_sb_off, 0, denom);
                    const int max_sc  = std::max(0, total_h - view_h);
                    int& sc = is_doc ? st->scroll_doc : st->scroll_snap;
                    sc = (ny * max_sc) / denom;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                int nd = -1, ns = -1, nb = -1, nsb = -1;
                if (PtInRect(&L.rc_docs_sb, pt))       nsb = 0;
                else if (PtInRect(&L.rc_snaps_sb, pt)) nsb = 1;
                else if (PtInRect(&L.rc_docs, pt)) {
                    const int idx = (my - static_cast<int>(L.rc_docs.top) + st->scroll_doc) / kDocRowH;
                    if (idx >= 0 && idx < static_cast<int>(st->docs.size())) nd = idx;
                } else if (PtInRect(&L.rc_snaps, pt)) {
                    ns = hit_test_snap_at_y(my, L.rc_snaps);
                }
                for (int i = 0; i < 4; ++i) {
                    if (PtInRect(&L.rc_btns[i], pt)) { nb = i; break; }
                }
                if (nd != st->hover_doc || ns != st->hover_snap || nb != st->hover_btn || nsb != st->hover_sb) {
                    const bool snap_changed = (ns != st->hover_snap);
                    st->hover_doc  = nd;
                    st->hover_snap = ns;
                    st->hover_btn  = nb;
                    st->hover_sb   = nsb;
                    if (snap_changed) {
                        if (ns >= 0) {
                            if (st->preview_hwnd && IsWindow(st->preview_hwnd) && IsWindowVisible(st->preview_hwnd)) {
                                show_snapshot_preview(hwnd, st, ns, L.split_x, static_cast<int>(L.rc_snaps.top), kSnpRowH);
                            } else {
                                SetTimer(hwnd, kTimerPreviewHover, 130, nullptr);
                            }
                        } else {
                            KillTimer(hwnd, kTimerPreviewHover);
                            hide_snapshot_preview(st);
                        }
                    }
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                KillTimer(hwnd, kTimerPreviewHover);
                hide_snapshot_preview(st);
                if (st->hover_doc != -1 || st->hover_snap != -1 || st->hover_btn != -1 || st->hover_sb != -1) {
                    st->hover_doc = st->hover_snap = st->hover_btn = st->hover_sb = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                KillTimer(hwnd, kTimerPreviewHover);
                hide_snapshot_preview(st);
                SetFocus(hwnd);
                const Layout L = calc_layout();
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };

                for (int p = 0; p < 2; ++p) {
                    const RECT& sb    = (p == 0) ? L.rc_docs_sb : L.rc_snaps_sb;
                    const RECT& lr    = (p == 0) ? L.rc_docs : L.rc_snaps;
                    const int total_h = (p == 0) ? static_cast<int>(st->docs.size()) * kDocRowH : st->total_rows_h;
                    const int sc      = (p == 0) ? st->scroll_doc : st->scroll_snap;
                    if (PtInRect(&sb, pt)) {
                        RECT th = thumb_rect(sb, total_h, sc, lr);
                        if (th.bottom > th.top) {
                            st->drag_sb_pane = p;
                            st->drag_sb_off  = PtInRect(&th, pt) ? (my - static_cast<int>(th.top))
                                                                 : (static_cast<int>(th.bottom - th.top) / 2);
                            SetCapture(hwnd);
                            return 0;
                        }
                    }
                }

                if (PtInRect(&L.rc_docs, pt) && mx < L.rc_docs_sb.left) {
                    st->active_pane = 0;
                    const int idx = (my - static_cast<int>(L.rc_docs.top) + st->scroll_doc) / kDocRowH;
                    if (idx >= 0 && idx < static_cast<int>(st->docs.size()) && idx != st->sel_doc) {
                        st->sel_doc = idx;
                        st->toast_text.clear();
                        browser_reload_snaps(st);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                if (PtInRect(&L.rc_snaps, pt) && mx < L.rc_snaps_sb.left) {
                    st->active_pane = 1;
                    const int idx = hit_test_snap_at_y(my, L.rc_snaps);
                    if (idx >= 0 && idx < static_cast<int>(st->snaps.size())) {
                        st->sel_snap = idx;
                        st->toast_text.clear();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }

                for (int i = 0; i < 4; ++i) {
                    if (PtInRect(&L.rc_btns[i], pt)) {
                        if (i == 0) {
                            browser_export_selected(hwnd, st);
                        } else if (i == 1 && st->engine) {
                            ShellExecuteW(nullptr, L"open", st->engine->store_.recovered_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                        } else if (i == 2 && st->engine) {
                            auto ps = st->engine->run_prune_now();
                            browser_reload_docs(st);
                            wchar_t buf[160]{};
                            std::swprintf(buf, 160, L"Pruned %llu checkpoints & %llu commits (%.1f MB used)",
                                          ps.checkpoints_pruned, ps.commits_pruned,
                                          static_cast<double>(ps.total_bytes_after) / (1024.0 * 1024.0));
                            st->toast_text = buf;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        } else if (i == 3) {
                            browser_reload_docs(st);
                            st->toast_text = L"History refreshed";
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                }
                return 0;
            }
            case WM_LBUTTONUP:
                if (st->drag_sb_pane != -1) {
                    st->drag_sb_pane = -1;
                    ReleaseCapture();
                }
                return 0;
            case WM_LBUTTONDBLCLK: {
                const Layout L = calc_layout();
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                if (PtInRect(&L.rc_snaps, pt) && pt.x < L.rc_snaps_sb.left) {
                    const int idx = hit_test_snap_at_y(pt.y, L.rc_snaps);
                    if (idx >= 0 && idx < static_cast<int>(st->snaps.size())) {
                        st->sel_snap = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        browser_export_selected(hwnd, st);
                    }
                }
                return 0;
            }
            case WM_MOUSEWHEEL: {
                KillTimer(hwnd, kTimerPreviewHover);
                hide_snapshot_preview(st);
                const Layout L = calc_layout();
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ScreenToClient(hwnd, &pt);
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (PtInRect(&L.rc_docs, pt)) {
                    st->scroll_doc += (delta > 0 ? -kDocRowH * 2 : kDocRowH * 2);
                    clamp_scroll(st->scroll_doc, static_cast<int>(st->docs.size()) * kDocRowH, L.rc_docs);
                } else {
                    st->scroll_snap += (delta > 0 ? -kSnpRowH * 3 : kSnpRowH * 3);
                    clamp_scroll(st->scroll_snap, st->total_rows_h, L.rc_snaps);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN: {
                const Layout L = calc_layout();
                if (wp == VK_UP || wp == VK_DOWN) {
                    const int dir = (wp == VK_UP) ? -1 : 1;
                    if (st->active_pane == 0 && !st->docs.empty()) {
                        st->sel_doc = std::clamp(st->sel_doc + dir, 0, static_cast<int>(st->docs.size()) - 1);
                        browser_reload_snaps(st);
                        const int view_h = std::max(1, static_cast<int>(L.rc_docs.bottom - L.rc_docs.top));
                        const int ry = st->sel_doc * kDocRowH;
                        if (ry < st->scroll_doc) st->scroll_doc = ry;
                        else if (ry + kDocRowH > st->scroll_doc + view_h) st->scroll_doc = ry + kDocRowH - view_h;
                    } else if (!st->snaps.empty()) {
                        st->sel_snap = std::clamp(st->sel_snap + dir, 0, static_cast<int>(st->snaps.size()) - 1);
                        if (const auto* row = find_row_for_snap(st->sel_snap)) {
                            const int view_h = std::max(1, static_cast<int>(L.rc_snaps.bottom - L.rc_snaps.top));
                            if (row->y_top < st->scroll_snap) st->scroll_snap = row->y_top;
                            else if (row->y_top + row->height > st->scroll_snap + view_h) {
                                st->scroll_snap = row->y_top + row->height - view_h;
                            }
                        }
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wp == VK_RETURN) {
                    browser_export_selected(hwnd, st);
                    return 0;
                }
                break;
            }
            case WM_PAINT: {
                if (st->engine) {
                    st->engine->palette_host_.clear_pending_resize_paint();
                    const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                    if (nt.signature != st->theme.signature) {
                        st->theme = nt;
                        if (st->preview_hwnd && IsWindow(st->preview_hwnd)) {
                            apply_csp_window_chrome(st->preview_hwnd, st->theme);
                            InvalidateRect(st->preview_hwnd, nullptr, FALSE);
                        }
                    }
                }
                const Layout L = calc_layout();
                clamp_scroll(st->scroll_doc,  static_cast<int>(st->docs.size()) * kDocRowH, L.rc_docs);
                clamp_scroll(st->scroll_snap, st->total_rows_h, L.rc_snaps);

                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                ensure_browser_bb(hdc, st, L.cw, L.ch);
                HDC mem = st->bb_dc ? st->bb_dc : hdc;

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                auto frame_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    SetDCBrushColor(mem, c);
                    FrameRect(mem, &r, dc_br);
                };
                auto draw_btn = [&](const RECT& r, const wchar_t* lbl, bool primary, bool hov, bool disabled = false) {
                    COLORREF bg = disabled ? st->theme.header_bg
                                : primary  ? (hov ? st->theme.accent_hover : st->theme.accent)
                                           : (hov ? st->theme.ctrl_hover   : st->theme.ctrl_fill);
                    COLORREF bd = disabled ? st->theme.subtab_border
                                : primary  ? st->theme.accent_bdr : st->theme.ctrl_border;
                    COLORREF fg = disabled ? st->theme.muted
                                : primary  ? st->theme.accent_text : st->theme.text;
                    fill_r(r, bg);
                    frame_r(r, bd);
                    SelectObject(mem, primary ? st->font_bold : st->font);
                    SetTextColor(mem, fg);
                    DrawTextW(mem, lbl, -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                };

                SetBkMode(mem, TRANSPARENT);
                fill_r(RECT{ 0, 0, L.cw, L.ch }, st->theme.bg);

                // ---- Top Header & Storage Usage Bar ----
                fill_r(L.rc_topbar, st->theme.header_bg);
                fill_r(RECT{ 0, kTopBarH - 1, L.cw, kTopBarH }, st->theme.group_border);

                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                RECT title_rc{ 12, 0, 175, kTopBarH - 1 };
                DrawTextW(mem, L"Time-Travel History", -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                // Subtle tracked file count pill
                wchar_t cnt_pill[48]{};
                std::swprintf(cnt_pill, 48, L"%zu %s", st->docs.size(), st->docs.size() == 1 ? L"file" : L"files");
                RECT pill_rc{ 146, 10, 200, kTopBarH - 10 };
                fill_r(pill_rc, st->theme.ctrl_fill);
                frame_r(pill_rc, st->theme.subtab_border);
                SelectObject(mem, st->font_small);
                SetTextColor(mem, st->theme.muted);
                DrawTextW(mem, cnt_pill, -1, &pill_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                // Storage usage meter (explicitly labeled "Used" + % so fill direction is unambiguous)
                const int meter_r = static_cast<int>(L.rc_btns[2].left) - 14;
                if (meter_r - 208 >= 150) {
                    const int bar_w = 92;
                    const int bar_x = meter_r - bar_w;
                    const int bar_y = (kTopBarH - 8) / 2;
                    RECT bar_bg{ bar_x, bar_y, meter_r, bar_y + 8 };
                    fill_r(bar_bg, st->theme.list_bg);
                    frame_r(bar_bg, st->theme.ctrl_border);
                    const double cap_mb = static_cast<double>(std::max<uint32_t>(1u, st->cap_mb));
                    const double frac   = std::clamp(st->used_mb / cap_mb, 0.0, 1.0);
                    const int pct       = static_cast<int>(frac * 100.0 + 0.5);
                    const int fw        = static_cast<int>(frac * static_cast<double>(bar_w - 2) + 0.5);
                    if (fw > 0) {
                        const COLORREF fill_c = (frac > 0.90) ? RGB(0xD9, 0x4E, 0x54)
                                              : (frac > 0.75) ? st->theme.caveat
                                                              : st->theme.accent;
                        fill_r(RECT{ bar_x + 1, bar_y + 1, bar_x + 1 + fw, bar_y + 7 }, fill_c);
                    }
                    auto fmt_sz = [](double mb, wchar_t* out, size_t n) {
                        if (mb >= 1024.0) std::swprintf(out, n, L"%.1f GB", mb / 1024.0);
                        else              std::swprintf(out, n, L"%.0f MB", mb);
                    };
                    wchar_t used_s[24]{}, cap_s[24]{}, mbuf[96]{};
                    fmt_sz(st->used_mb, used_s, 24);
                    fmt_sz(cap_mb, cap_s, 24);
                    const int avail_txt_w = (bar_x - 8) - 208;
                    if (avail_txt_w >= 175) {
                        std::swprintf(mbuf, 96, L"Used: %s / %s (%d%%)", used_s, cap_s, pct);
                    } else {
                        std::swprintf(mbuf, 96, L"%s / %s used", used_s, cap_s);
                    }
                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, (frac > 0.85) ? st->theme.caveat : st->theme.muted);
                    RECT mtxt{ 208, 0, bar_x - 8, kTopBarH - 1 };
                    DrawTextW(mem, mbuf, -1, &mtxt, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                }

                draw_btn(L.rc_btns[2], L"Prune",   false, st->hover_btn == 2);
                draw_btn(L.rc_btns[3], L"Refresh", false, st->hover_btn == 3);

                // ---- Sub-headers for Left & Right Panes ----
                fill_r(L.rc_docs_hdr,  st->theme.subtab_bg);
                fill_r(L.rc_snaps_hdr, st->theme.subtab_bg);
                fill_r(RECT{ 0, L.rc_docs_hdr.bottom - 1, L.cw, L.rc_docs_hdr.bottom }, st->theme.group_border);
                fill_r(RECT{ L.split_x, kTopBarH, L.split_x + 1, L.rc_footer.top }, st->theme.group_border);

                SelectObject(mem, st->font_badge);
                SetTextColor(mem, st->theme.muted);
                RECT dh1{ L.rc_docs_hdr.left + 10, L.rc_docs_hdr.top, L.rc_docs_hdr.right - 8, L.rc_docs_hdr.bottom - 1 };
                DrawTextW(mem, L"DOCUMENTS", -1, &dh1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                RECT dh2{ L.rc_snaps_hdr.left + 12, L.rc_snaps_hdr.top, L.rc_snaps_hdr.right - 165, L.rc_snaps_hdr.bottom - 1 };
                DrawTextW(mem, L"TIMELINE SNAPSHOTS  (NEWEST FIRST)", -1, &dh2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (!st->snaps.empty()) {
                    wchar_t scnt[64]{};
                    if (st->crash_count > 0) {
                        std::swprintf(scnt, 64, L"%d %s  \x00B7  %zu items",
                                      st->crash_count, st->crash_count == 1 ? L"crash" : L"crashes", st->snaps.size());
                        SetTextColor(mem, st->theme.is_dark ? RGB(0xF0, 0x7A, 0x7E) : RGB(0xB8, 0x26, 0x2B));
                    } else {
                        std::swprintf(scnt, 64, L"%zu items", st->snaps.size());
                    }
                    RECT dh2r{ L.rc_snaps_hdr.right - 160, L.rc_snaps_hdr.top, L.rc_snaps_hdr.right - 10, L.rc_snaps_hdr.bottom - 1 };
                    SelectObject(mem, st->font_small);
                    DrawTextW(mem, scnt, -1, &dh2r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                }

                // ---- Left Pane: Rich 2-Line Document Cards ----
                fill_r(L.rc_docs, st->theme.list_bg);
                {
                    const int saved = SaveDC(mem);
                    IntersectClipRect(mem, L.rc_docs.left, L.rc_docs.top, L.rc_docs_sb.left, L.rc_docs.bottom);
                    const int cnt = static_cast<int>(st->docs.size());
                    if (cnt == 0) {
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, st->theme.muted);
                        RECT er{ L.rc_docs.left + 14, L.rc_docs.top + 16, L.rc_docs_sb.left - 12, L.rc_docs.bottom - 10 };
                        DrawTextW(mem, L"No tracked .clip files yet.\nDraw or save any canvas to begin continuous backup.", -1, &er, DT_LEFT | DT_TOP | DT_WORDBREAK);
                    } else {
                        const int first = std::max(0, st->scroll_doc / kDocRowH);
                        const int vis_n = (static_cast<int>(L.rc_docs.bottom - L.rc_docs.top) / kDocRowH) + 2;
                        for (int i = first; i < cnt && i <= first + vis_n; ++i) {
                            const auto& d = st->docs[static_cast<size_t>(i)];
                            const int y = static_cast<int>(L.rc_docs.top) + i * kDocRowH - st->scroll_doc;
                            RECT rr{ L.rc_docs.left, y, L.rc_docs_sb.left, y + kDocRowH };
                            const bool sel = (i == st->sel_doc);
                            const bool hov = (i == st->hover_doc);
                            fill_r(rr, sel ? st->theme.list_sel : (hov ? st->theme.ctrl_hover : ((i & 1) ? st->theme.list_alt : st->theme.list_bg)));
                            fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, st->theme.subtab_bg);
                            if (sel) {
                                fill_r(RECT{ rr.left, rr.top, rr.left + 3, rr.bottom - 1 }, st->theme.accent_bdr);
                            }
                            SelectObject(mem, st->font_bold);
                            SetTextColor(mem, sel ? st->theme.accent_text : st->theme.text);
                            RECT t1{ rr.left + 11, rr.top + 5, rr.right - 8, rr.top + 23 };
                            DrawTextW(mem, d.display_name.c_str(), -1, &t1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                            wchar_t sub[96]{};
                            std::swprintf(sub, 96, L"%lld edits \x00B7 %lld base", d.commit_count, d.checkpoint_count);
                            SelectObject(mem, st->font_small);
                            SetTextColor(mem, sel ? st->theme.accent_text : st->theme.muted);
                            RECT t2{ rr.left + 11, rr.top + 23, rr.right - 8, rr.bottom - 4 };
                            DrawTextW(mem, sub, -1, &t2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        }
                    }
                    RestoreDC(mem, saved);
                    fill_r(L.rc_docs_sb, st->theme.sb_track);
                    RECT th = thumb_rect(L.rc_docs_sb, static_cast<int>(st->docs.size()) * kDocRowH, st->scroll_doc, L.rc_docs);
                    if (th.bottom > th.top) {
                        fill_r(th, (st->hover_sb == 0 || st->drag_sb_pane == 0) ? st->theme.sb_hover : st->theme.sb_thumb);
                    }
                }

                // ---- Right Pane: Visual Timeline Rail + Crash/Session/Day/Break Landmarks ----
                fill_r(L.rc_snaps, st->theme.list_bg);
                {
                    const int saved = SaveDC(mem);
                    IntersectClipRect(mem, L.rc_snaps.left, L.rc_snaps.top, L.rc_snaps_sb.left, L.rc_snaps.bottom);
                    const int n_rows = static_cast<int>(st->rows.size());
                    if (n_rows == 0) {
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, st->theme.muted);
                        RECT er{ L.rc_snaps.left + 16, L.rc_snaps.top + 16, L.rc_snaps_sb.left - 12, L.rc_snaps.bottom - 10 };
                        DrawTextW(mem, L"Select a document on the left to browse its continuous timeline snapshots.", -1, &er, DT_LEFT | DT_TOP | DT_WORDBREAK);
                    } else {
                        const int rail_x   = static_cast<int>(L.rc_snaps.left) + 18;
                        const int view_top = static_cast<int>(L.rc_snaps.top);
                        const int view_bot = static_cast<int>(L.rc_snaps.bottom);
                        const int64_t now_ep = (st->now_epoch > 0) ? st->now_epoch : history_util::utc_now_epoch_sec();

                        const COLORREF col_crash_bg  = st->theme.is_dark ? RGB(0x3B, 0x1D, 0x20) : RGB(0xFD, 0xE8, 0xE8);
                        const COLORREF col_crash_bdr = st->theme.is_dark ? RGB(0xD9, 0x4E, 0x54) : RGB(0xC8, 0x28, 0x2E);
                        const COLORREF col_crash_fg  = st->theme.is_dark ? RGB(0xFF, 0xB8, 0xBA) : RGB(0x8E, 0x18, 0x1D);
                        const COLORREF col_sess_bg   = st->theme.is_dark ? RGB(0x1E, 0x2A, 0x36) : RGB(0xE8, 0xF1, 0xFA);
                        const COLORREF col_sess_fg   = st->theme.is_dark ? RGB(0x7E, 0xB8, 0xE6) : RGB(0x22, 0x5E, 0x94);
                        const COLORREF col_day_bg    = st->theme.is_dark ? RGB(0x28, 0x28, 0x2A) : RGB(0xE4, 0xE6, 0xEA);

                        for (int ri = 0; ri < n_rows; ++ri) {
                            const auto& row = st->rows[static_cast<size_t>(ri)];
                            const int y = view_top + row.y_top - st->scroll_snap;
                            const int yb = y + row.height;
                            if (yb <= view_top) continue;
                            if (y >= view_bot) break;

                            RECT rr{ L.rc_snaps.left, y, L.rc_snaps_sb.left, yb };
                            const int cy = y + row.height / 2;

                            if (row.is_landmark) {
                                if (row.landmark_kind == TimelineLandmarkKind::DayHeader) {
                                    fill_r(rr, col_day_bg);
                                    fill_r(RECT{ rr.left, rr.top, rr.right, rr.top + 1 }, st->theme.group_border);
                                    fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, st->theme.group_border);
                                    SelectObject(mem, st->font_badge);
                                    SetTextColor(mem, st->theme.muted);
                                    RECT dr{ rr.left + 12, rr.top, rr.right - 12, rr.bottom };
                                    DrawTextW(mem, row.title.c_str(), -1, &dr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                                } else if (row.landmark_kind == TimelineLandmarkKind::Crash) {
                                    fill_r(rr, col_crash_bg);
                                    fill_r(RECT{ rr.left, rr.top, rr.left + 3, rr.bottom }, col_crash_bdr);
                                    fill_r(RECT{ rr.left, rr.top, rr.right, rr.top + 1 }, col_crash_bdr);
                                    fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, col_crash_bdr);

                                    // Broken rail with bold crimson warning node
                                    if (ri > 0)          fill_r(RECT{ rail_x, y, rail_x + 1, cy - 6 }, col_crash_bdr);
                                    if (ri + 1 < n_rows) fill_r(RECT{ rail_x, cy + 7, rail_x + 1, yb }, col_crash_bdr);
                                    RECT node_r{ rail_x - 5, cy - 5, rail_x + 6, cy + 6 };
                                    fill_r(node_r, col_crash_bdr);
                                    SelectObject(mem, st->font_badge);
                                    SetTextColor(mem, RGB(0xFF, 0xFF, 0xFF));
                                    DrawTextW(mem, L"!", -1, &node_r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                                    // Crimson CRASH pill badge
                                    RECT bdg{ rail_x + 12, cy - 8, rail_x + 58, cy + 9 };
                                    fill_r(bdg, col_crash_bdr);
                                    SelectObject(mem, st->font_badge);
                                    SetTextColor(mem, RGB(0xFF, 0xFF, 0xFF));
                                    DrawTextW(mem, L"CRASH", -1, &bdg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                                    // Right-aligned crash detail (PID + clock + relative age)
                                    const int det_w = 185;
                                    RECT detr{ rr.right - det_w - 8, y, rr.right - 8, yb };
                                    SelectObject(mem, st->font_small);
                                    SetTextColor(mem, col_crash_fg);
                                    DrawTextW(mem, row.detail.c_str(), -1, &detr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                                    // Crash headline
                                    SelectObject(mem, st->font_bold);
                                    SetTextColor(mem, col_crash_fg);
                                    RECT tr{ bdg.right + 8, y, detr.left - 8, yb };
                                    DrawTextW(mem, row.title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                                } else if (row.landmark_kind == TimelineLandmarkKind::SessionStart) {
                                    fill_r(rr, col_sess_bg);
                                    fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, st->theme.subtab_bg);
                                    if (ri > 0)          fill_r(RECT{ rail_x, y, rail_x + 1, cy - 4 }, st->theme.group_border);
                                    if (ri + 1 < n_rows) fill_r(RECT{ rail_x, cy + 5, rail_x + 1, yb }, st->theme.group_border);
                                    fill_r(RECT{ rail_x - 3, cy - 3, rail_x + 4, cy + 4 }, col_sess_fg);

                                    RECT bdg{ rail_x + 12, cy - 7, rail_x + 64, cy + 8 };
                                    fill_r(bdg, st->theme.header_bg);
                                    frame_r(bdg, col_sess_fg);
                                    SelectObject(mem, st->font_badge);
                                    SetTextColor(mem, col_sess_fg);
                                    DrawTextW(mem, L"SESSION", -1, &bdg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                                    const int det_w = 175;
                                    RECT detr{ rr.right - det_w - 8, y, rr.right - 8, yb };
                                    SelectObject(mem, st->font_small);
                                    SetTextColor(mem, st->theme.muted);
                                    DrawTextW(mem, row.detail.c_str(), -1, &detr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                                    SelectObject(mem, st->font_small);
                                    SetTextColor(mem, col_sess_fg);
                                    RECT tr{ bdg.right + 8, y, detr.left - 8, yb };
                                    DrawTextW(mem, row.title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                                } else {
                                    // TimeBreak divider
                                    fill_r(rr, st->theme.list_bg);
                                    if (ri > 0)          fill_r(RECT{ rail_x, y, rail_x + 1, yb }, st->theme.group_border);
                                    fill_r(RECT{ rail_x + 12, cy, rr.right - 12, cy + 1 }, st->theme.subtab_border);
                                    SelectObject(mem, st->font_small);
                                    SIZE tsz{};
                                    GetTextExtentPoint32W(mem, row.title.c_str(), static_cast<int>(row.title.size()), &tsz);
                                    const int bw = tsz.cx + 16;
                                    const int bx = rail_x + 20;
                                    RECT pill{ bx, cy - 8, bx + bw, cy + 9 };
                                    fill_r(pill, st->theme.list_bg);
                                    frame_r(pill, st->theme.subtab_border);
                                    SetTextColor(mem, st->theme.muted);
                                    DrawTextW(mem, row.title.c_str(), -1, &pill, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                                }
                                continue;
                            }

                            // ---- Regular Snapshot Row ----
                            if (row.snap_index < 0 || static_cast<size_t>(row.snap_index) >= st->snaps.size()) continue;
                            const auto& s = st->snaps[static_cast<size_t>(row.snap_index)];
                            const bool sel = (row.snap_index == st->sel_snap);
                            const bool hov = (row.snap_index == st->hover_snap);
                            fill_r(rr, sel ? st->theme.list_sel : (hov ? st->theme.ctrl_hover : ((row.snap_index & 1) ? st->theme.list_alt : st->theme.list_bg)));
                            fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, st->theme.subtab_bg);
                            if (sel) {
                                fill_r(RECT{ rr.left, rr.top, rr.left + 3, rr.bottom - 1 }, st->theme.accent_bdr);
                            } else if (row.is_pre_crash) {
                                fill_r(RECT{ rr.left, rr.top, rr.left + 2, rr.bottom - 1 }, col_crash_bdr);
                            }

                            // Continuous vertical timeline rail + event node
                            if (ri > 0)          fill_r(RECT{ rail_x, y, rail_x + 1, cy - 4 }, st->theme.group_border);
                            if (ri + 1 < n_rows) fill_r(RECT{ rail_x, cy + 5, rail_x + 1, yb }, st->theme.group_border);

                            const wchar_t* tag = L"EDIT";
                            COLORREF node_col = st->theme.accent;
                            if (s.op_kind == 11)                         { tag = L"SAVE"; node_col = RGB(0x4E, 0xB8, 0x7A); }
                            else if (s.op_kind == 10)                    { tag = L"OPEN"; node_col = RGB(0x4E, 0xA8, 0xC8); }
                            else if (s.is_checkpoint || s.op_kind == 12) { tag = L"AUTO"; node_col = RGB(0xD8, 0xA2, 0x4A); }
                            else if (s.op_kind == 4)                     { tag = L"UNDO"; node_col = RGB(0xA6, 0x78, 0xD8); }
                            else if (s.op_kind == 3)                     { tag = L"REDO"; node_col = RGB(0xA6, 0x78, 0xD8); }

                            if (row.is_pre_crash) {
                                frame_r(RECT{ rail_x - 5, cy - 5, rail_x + 6, cy + 6 }, col_crash_bdr);
                            }
                            fill_r(RECT{ rail_x - 3, cy - 3, rail_x + 4, cy + 4 }, node_col);

                            // Compact event badge pill
                            RECT bdg{ rail_x + 12, cy - 8, rail_x + 54, cy + 9 };
                            fill_r(bdg, sel ? st->theme.accent_hover : st->theme.header_bg);
                            frame_r(bdg, node_col);
                            SelectObject(mem, st->font_badge);
                            SetTextColor(mem, sel ? st->theme.accent_text : node_col);
                            DrawTextW(mem, tag, -1, &bdg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                            // Optional inline landmark chip (PRE-CRASH or LATEST)
                            int txt_left = bdg.right + 8;
                            if (row.is_pre_crash) {
                                RECT pc{ txt_left, cy - 8, txt_left + 68, cy + 9 };
                                fill_r(pc, sel ? col_crash_bdr : col_crash_bg);
                                frame_r(pc, col_crash_bdr);
                                SelectObject(mem, st->font_badge);
                                SetTextColor(mem, sel ? RGB(0xFF, 0xFF, 0xFF) : col_crash_fg);
                                DrawTextW(mem, L"PRE-CRASH", -1, &pc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                                txt_left = pc.right + 7;
                            } else if (row.is_latest_snap) {
                                RECT lt{ txt_left, cy - 8, txt_left + 50, cy + 9 };
                                fill_r(lt, sel ? st->theme.accent_hover : st->theme.subtab_bg);
                                frame_r(lt, st->theme.accent_bdr);
                                SelectObject(mem, st->font_badge);
                                SetTextColor(mem, sel ? st->theme.accent_text : st->theme.accent_bdr);
                                DrawTextW(mem, L"LATEST", -1, &lt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                                txt_left = lt.right + 7;
                            }

                            // Right-aligned concise clock + relative age (day is shown on Day Header!)
                            std::wstring ts = history_util::format_local_clock_time(s.created_epoch, true);
                            if (now_ep - s.created_epoch < 86400LL) {
                                ts += L"  \x00B7  " + history_util::format_relative_age(s.created_epoch, now_ep);
                            }
                            const int ts_w = 148;
                            RECT tsr{ rr.right - ts_w - 8, y, rr.right - 8, yb };
                            SelectObject(mem, st->font_small);
                            SetTextColor(mem, sel ? st->theme.accent_text : st->theme.muted);
                            DrawTextW(mem, ts.c_str(), -1, &tsr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                            // Snapshot label + optional size delta
                            std::wstring lbl = utf8_to_wide(s.label);
                            if (row.size_delta_bytes != 0 && std::llabs(row.size_delta_bytes) >= 100LL * 1024LL) {
                                wchar_t dbuf[32]{};
                                const double dmb = static_cast<double>(row.size_delta_bytes) / (1024.0 * 1024.0);
                                std::swprintf(dbuf, 32, L" (%+.1f MB)", dmb);
                                lbl += dbuf;
                            } else if (s.dirty_tiles > 0) {
                                lbl += L"  (" + std::to_wstring(s.dirty_tiles) + L" tiles)";
                            }
                            SelectObject(mem, (s.op_kind == 11 || row.is_pre_crash) ? st->font_bold : st->font);
                            SetTextColor(mem, sel ? st->theme.accent_text : st->theme.text);
                            RECT lr_txt{ txt_left, y, tsr.left - 8, yb };
                            DrawTextW(mem, lbl.c_str(), -1, &lr_txt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        }
                    }
                    RestoreDC(mem, saved);
                    fill_r(L.rc_snaps_sb, st->theme.sb_track);
                    RECT th = thumb_rect(L.rc_snaps_sb, st->total_rows_h, st->scroll_snap, L.rc_snaps);
                    if (th.bottom > th.top) {
                        fill_r(th, (st->hover_sb == 1 || st->drag_sb_pane == 1) ? st->theme.sb_hover : st->theme.sb_thumb);
                    }
                }

                // ---- Bottom Inspector & Action Footer ----
                fill_r(L.rc_footer, st->theme.header_bg);
                fill_r(RECT{ 0, L.rc_footer.top, L.cw, L.rc_footer.top + 1 }, st->theme.group_border);

                const bool has_sel = (st->sel_doc >= 0 && static_cast<size_t>(st->sel_doc) < st->docs.size() &&
                                      st->sel_snap >= 0 && static_cast<size_t>(st->sel_snap) < st->snaps.size());
                const int info_right = static_cast<int>(L.rc_btns[1].left) - 12;
                if (info_right > 40) {
                    std::wstring l1, l2;
                    if (!st->toast_text.empty()) {
                        l1 = st->toast_text;
                        l2 = L"Recovered .clip copies are saved safely without overwriting your open file.";
                    } else if (has_sel) {
                        const auto& d = st->docs[static_cast<size_t>(st->sel_doc)];
                        const auto& s = st->snaps[static_cast<size_t>(st->sel_snap)];
                        l1 = d.display_name + L"  \x2014  " + utf8_to_wide(s.label);
                        l2 = !d.file_path.empty() ? d.file_path : L"Double-click any snapshot to export a verified .clip copy.";
                    } else {
                        l1 = L"Ready";
                        l2 = L"Double-click any snapshot to recover a verified .clip copy.";
                    }
                    SelectObject(mem, st->font_bold);
                    SetTextColor(mem, !st->toast_text.empty() ? st->theme.caveat : st->theme.text);
                    RECT f1{ 12, L.rc_footer.top + 8, info_right, L.rc_footer.top + 26 };
                    DrawTextW(mem, l1.c_str(), -1, &f1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.muted);
                    RECT f2{ 12, L.rc_footer.top + 27, info_right, L.rc_footer.bottom - 6 };
                    DrawTextW(mem, l2.c_str(), -1, &f2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }

                draw_btn(L.rc_btns[1], L"Open Folder",   false, st->hover_btn == 1);
                draw_btn(L.rc_btns[0], L"Recover .clip", true,  st->hover_btn == 0 && has_sel, !has_sel);

                if (mem != hdc) {
                    BitBlt(hdc, 0, 0, L.cw, L.ch, mem, 0, 0, SRCCOPY);
                }
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_NCDESTROY: {
                KillTimer(hwnd, kTimerPreviewHover);
                if (st->preview_hwnd && IsWindow(st->preview_hwnd)) {
                    DestroyWindow(st->preview_hwnd);
                    st->preview_hwnd = nullptr;
                }
                clear_preview_cache(st);
                destroy_browser_bb(st);
                if (st->font)       DeleteObject(st->font);
                if (st->font_bold)  DeleteObject(st->font_bold);
                if (st->font_small) DeleteObject(st->font_small);
                if (st->font_badge) DeleteObject(st->font_badge);
                delete st;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    CspNativePaletteHost palette_host_;

    uint8_t*           exe_base_            = nullptr;
    uint64_t           canvas_model_vtable_ = 0;
    TileHandleLockFn   fn_tile_lock_        = nullptr;
    TileHandleUnlockFn fn_tile_unlock_      = nullptr;
    TurboStats*        stats_               = nullptr;

    HistoryJournalStore store_;
    std::atomic<bool>     ready_{false};
    std::atomic<bool>     enabled_{true};
    std::atomic<uint32_t> debounce_ms_{1000};
    std::atomic<uint32_t> checkpoint_idle_sec_{30};
    std::atomic<uint32_t> budget_mb_{2048};
    std::atomic<uint32_t> retention_days_{14};
    std::atomic<bool>     atomic_save_{true};
    std::atomic<bool>     crash_prompt_{true};
    std::atomic<bool>     replace_autorec_{true};

    std::atomic<HWND>     msg_hwnd_{nullptr};
    std::atomic<bool>     crash_check_scheduled_{false};
    std::atomic<uint64_t> last_edit_tick_{0};
    std::atomic<uint64_t> last_index_ms_{0};
    std::atomic<bool>     force_reindex_{false};
    std::atomic<bool>     structural_dirty_{false};
    std::atomic<int32_t>  pending_op_kind_{2};

    std::atomic<void*>    dirty_ring_[kDirtyRingSize]{};
    std::atomic<uint32_t> dirty_write_idx_{0};
    std::atomic<uint32_t> dirty_read_idx_{0};

    std::mutex state_mtx_;
    std::unordered_map<void*, OpenChunkInfo> open_chunks_;
    std::string  active_doc_id_;
    std::wstring active_doc_path_;
    uint64_t     last_topo_hash_   = 0;
    uint32_t     last_layer_count_ = 0;
    std::vector<OffscreenSpan> offscreen_spans_;
    std::unordered_map<std::string, int64_t> doc_latest_cp_;
    std::unordered_map<std::string, std::unordered_map<std::string, std::pair<std::string, std::string>>> doc_layer_ext_map_;

    std::mutex          bg_mtx_;
    std::deque<BgTask>  bg_queue_;
    HANDLE              wake_event_    = nullptr;
    HANDLE              worker_thread_ = nullptr;
    std::atomic<bool>   stop_worker_{false};
};

} // namespace csp_turbo
