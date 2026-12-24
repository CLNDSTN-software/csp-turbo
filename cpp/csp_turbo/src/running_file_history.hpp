#pragma once

#include "csp_symbol_table.hpp"

#include "auto_tool_switch.hpp"
#include "bug_report_log.hpp"
#include "clip_save_turbo.hpp"
#include "config_and_stats.hpp"
#include "csp_native_palette_host.hpp"
#include "csp_theme.hpp"
#include "history_journal.hpp"
#include "panel_space_pan.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <iterator>
#include <memory>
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
using TileHandleLockFn      = uint8_t*(__fastcall*)(void* handle, int32_t mode);
using TileHandleUnlockFn    = void(__fastcall*)(void* handle);
using TileEntryLockReadFn   = uint8_t*(__fastcall*)(void* tile_entry);
using TileEntryUnlockReadFn = void(__fastcall*)(void* tile_entry);
using HistoryIdleTriggerFn  = bool(*)(void* ctx);

// The drawing in front: its history id and its file, always as a pair. A path that belongs to another id is dropped,
// so the pair can lack a path but can never name the wrong file.
class ActiveDocument {
public:
    const std::string&  id()   const noexcept { return id_; }
    const std::wstring& path() const noexcept { return path_; }

    void set(std::string doc_id, std::wstring path) {
        if (!history_util::path_matches_doc_id(doc_id, path)) path.clear();
        id_   = std::move(doc_id);
        path_ = std::move(path);
    }

private:
    std::string  id_;
    std::wstring path_;
};
// It takes the place of the two separate members that an already running session was built with.
static_assert(sizeof(ActiveDocument) == sizeof(std::string) + sizeof(std::wstring),
              "ActiveDocument must keep the memory layout of the separate id and path members");

class RunningFileHistoryEngine {
public:
    static constexpr uint32_t kDirtyRingSize    = 16384; // power of 2
    static constexpr UINT     kMsgFlushDirty    = WM_APP + 0x61;
    static constexpr UINT     kMsgShowCrash     = WM_APP + 0x62;
    static constexpr UINT     kMsgArmTimers     = WM_APP + 0x63;
    static constexpr UINT_PTR kTimerDebounce        = 101;
    static constexpr UINT_PTR kTimerCrashChk        = 102;
    static constexpr UINT_PTR kTimerIdleBackup      = 103;
    static constexpr UINT_PTR kTimerDeferredPreview = 104;
    static constexpr UINT_PTR kTimerWorkerRestart   = 105;

    void init(uint8_t* exe_base, const TurboConfig& cfg, TurboStats* stats) {
        stats_ = stats;
        bind_runtime_symbols(exe_base);
        update_config(cfg);
        configure_palette_host(exe_base);

        if (!cfg.feature_file_history) return;

        std::string err;
        const std::wstring dir = cfg.history_dir[0] ? std::wstring(cfg.history_dir) : std::wstring(paths::history_dir());
        if (!store_.open(dir, err)) {
            return;
        }
        ready_.store(true, std::memory_order_release);

        if (auto ax = get_aux()) {
            const std::wstring edir = store_.emergency_sidecar_dir();
            wcsncpy_s(ax->emergency_dir_pod, MAX_PATH, edir.c_str(), _TRUNCATE);
            history_util::ensure_directory_recursive(ax->emergency_dir_pod);
            ax->emergency_flushed.store(0u, std::memory_order_release);
            s_emergency_active_aux_.store(ax.get(), std::memory_order_release);
        }
        (void)store_.ingest_emergency_sidecars(false);

        // Start low-priority background writer & pruner thread
        stop_worker_.store(false, std::memory_order_release);
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        worker_thread_ = CreateThread(nullptr, 0, &RunningFileHistoryEngine::worker_proc, this, 0, nullptr);

        // Bootstrap existing document checkpoint layer maps asynchronously from history.db
        enqueue_layer_map_bootstrap();
    }

    void update_config(const TurboConfig& cfg) noexcept {
        const bool active = cfg.enabled && cfg.feature_file_history;
        enabled_.store(active, std::memory_order_relaxed);
        debounce_ms_.store(cfg.history_debounce_ms, std::memory_order_relaxed);
        checkpoint_idle_sec_.store(cfg.history_checkpoint_idle_sec, std::memory_order_relaxed);
        budget_mb_.store(cfg.history_budget_mb, std::memory_order_relaxed);
        retention_days_.store(cfg.history_retention_days, std::memory_order_relaxed);
        atomic_save_.store(cfg.history_atomic_save, std::memory_order_relaxed);
        crash_prompt_.store(cfg.history_crash_prompt, std::memory_order_relaxed);
        replace_autorec_.store(cfg.history_replace_stock_autorecovery, std::memory_order_relaxed);

        // If user lowered "Backup when idle" while an unbacked edit is pending, re-arm idle timer
        if (is_ready() && active && cfg.history_checkpoint_idle_sec > 0) {
            if (auto ax = try_get_aux(); ax && ax->unbacked_edit_pending.load(std::memory_order_acquire)) {
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) {
                    PostMessageW(mh, kMsgArmTimers, 1, 0);
                }
            }
        }
    }

    using GetMipLevelFn     = BoostSharedPtr*(__fastcall*)(void* mip_chain, BoostSharedPtr* out_sp, int32_t level);
    using AccCtorFn         = void(__fastcall*)(void* acc, void* offscreen);
    using AccDtorFn         = void(__fastcall*)(void* acc);
    using AccLockRectFn     = int32_t(__fastcall*)(void* acc, int32_t mode, const int32_t* rect);
    using AccSeekFn         = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);
    using AccPtrFn          = uint8_t*(__fastcall*)(void* acc);
    using AccIntFn          = int32_t(__fastcall*)(void* acc);
    using PWOffCreateFn     = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using PWOffInitRgbaFn   = void(__fastcall*)(void* offscreen, int32_t w, int32_t h, int32_t bpc);
    using Void1Fn           = void(__fastcall*)(void* obj);

    struct HistoryPreviewHostCallbacks {
        using CompositeStackFn = void(__fastcall*)(
            void* renderer, BoostSharedPtr* sp_root_layer, const int32_t* tile_rect,
            void* dst_offscreen, void* base_offscreen, void* arg6, double zoom,
            int32_t fill_bg, const uint8_t* bg_color,
            int32_t arg10, int32_t arg11, int32_t arg12, int32_t arg13);
        CompositeStackFn orig_composite_stack = nullptr;
        void (*enter_isolated_render_scope)() noexcept = nullptr;
        void (*leave_isolated_render_scope)() noexcept = nullptr;
        bool (*is_composite_unsafe_now)() noexcept     = nullptr;
    };

    void bind_preview_host_callbacks(const HistoryPreviewHostCallbacks& cbs) noexcept {
        if (auto ax = get_aux()) {
            ax->preview_host_cbs = cbs;
        }
    }

    // Called on hot-reload child DLL unload to release this generation's out-of-line AuxState
    // preview resources (cached Tier-2 PWOffscreen, weak refs, host callbacks) without touching Gen-0 state!
    void release_generation_preview_resources() noexcept {
        if (auto ax = try_get_aux()) {
            AuxState* expected = ax.get();
            s_emergency_active_aux_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            ax->preview_host_cbs = {};
            release_tier2_offscreen(ax.get());
            release_all_mip_refs(ax.get());
        }
        erase_aux();
    }

    bool is_history_palette_visible() const noexcept { return palette_host_.is_visible(); }
    void hide_history_palette() noexcept { palette_host_.hide(); }

    void mark_session_running_fast() noexcept {
        if (!is_ready()) return;
        __try {
            store_.mark_session_running();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void mark_clean_exit_fast() noexcept {
        if (!is_ready() || FatalCrashLatch::is_fatal_crash_cross_gen()) return;
        __try {
            store_.mark_clean_exit_now();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    template <typename Ax, typename SpanT, size_t SpanCap>
    static bool copy_emergency_header_pod_seh(
        const Ax*                          ax,
        wchar_t                            (&out_dir)[MAX_PATH],
        char                               (&out_doc_id)[64],
        int64_t&                           out_cp_id,
        uint32_t&                          out_pid,
        uint32_t&                          out_span_cnt,
        SpanT                              (&out_spans)[SpanCap],
        TileEntryLockReadFn&               out_lock_read,
        TileEntryUnlockReadFn&             out_unlock_read
    ) noexcept {
        if (!ax) return false;
        __try {
            std::memcpy(out_dir, ax->emergency_dir_pod, sizeof(out_dir));
            std::memcpy(out_doc_id, ax->active_doc_id_pod, sizeof(out_doc_id));
            out_cp_id = ax->active_cp_id_pod.load(std::memory_order_acquire);
            out_pid   = (ax->emergency_pid_override_pod != 0u) ? ax->emergency_pid_override_pod : GetCurrentProcessId();
            const uint32_t buf_idx = ax->emergency_span_active.load(std::memory_order_acquire) & 1u;
            const uint32_t raw_cnt = ax->emergency_span_count[buf_idx].load(std::memory_order_acquire);
            out_span_cnt = (raw_cnt <= SpanCap) ? raw_cnt : static_cast<uint32_t>(SpanCap);
            if (out_span_cnt > 0u) {
                std::memcpy(out_spans, ax->emergency_spans[buf_idx], out_span_cnt * sizeof(SpanT));
            }
            out_lock_read   = ax->fn_te_lock_read;
            out_unlock_read = ax->fn_te_unlock_read;
            return out_dir[0] != L'\0' && out_doc_id[0] != '\0';
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void set_emergency_context_for_test(const std::string& doc_id, int64_t cp_id, uint32_t pid_override = 0u) noexcept {
        if (auto ax = get_aux()) {
            const std::wstring edir = store_.emergency_sidecar_dir();
            if (!edir.empty()) {
                wcsncpy_s(ax->emergency_dir_pod, MAX_PATH, edir.c_str(), _TRUNCATE);
                history_util::ensure_directory_recursive(ax->emergency_dir_pod);
            }
            publish_emergency_doc_pod(ax.get(), doc_id, cp_id);
            ax->emergency_pid_override_pod = pid_override;
            ax->emergency_flushed.store(0u, std::memory_order_release);
            s_emergency_active_aux_.store(ax.get(), std::memory_order_release);
        }
    }

    void reset_emergency_flushed_for_test() noexcept {
        if (auto ax = try_get_aux()) {
            ax->emergency_flushed.store(0u, std::memory_order_release);
        }
    }

    // Allocation-free, lock-free, SQLite-free emergency crash sidecar flush!
    // Called from VersionAndTraceManager unhandled exception callback under FatalCrashLatch.
    void emergency_crash_flush_noexcept(HANDLE crash_file) noexcept {
        if (!is_ready()) return;
        AuxState* ax = s_emergency_active_aux_.load(std::memory_order_acquire);
        if (!ax) return;
        if (ax->emergency_flushed.exchange(1u, std::memory_order_acq_rel) != 0u) return;

        // Static POD scratch avoids large stack frames (critical on stack-overflow crashes!)
        struct EmergencyScratchPod {
            wchar_t                    dir[MAX_PATH];
            wchar_t                    file_path[MAX_PATH];
            char                       doc_id[64];
            AuxState::PodOffscreenSpan spans[AuxState::kMaxEmergencySpans];
            uint8_t                    tile_buf[history_util::kCtemMaxTileBytes];
        };
        static EmergencyScratchPod s_sc{};
        std::memset(&s_sc.dir, 0, sizeof(s_sc.dir));
        std::memset(&s_sc.file_path, 0, sizeof(s_sc.file_path));
        std::memset(&s_sc.doc_id, 0, sizeof(s_sc.doc_id));

        int64_t cp_id = 0;
        uint32_t pid = 0u;
        uint32_t span_cnt = 0u;
        TileEntryLockReadFn fn_te_lock = nullptr;
        TileEntryUnlockReadFn fn_te_unlock = nullptr;
        if (!copy_emergency_header_pod_seh(
                ax, s_sc.dir, s_sc.doc_id, cp_id, pid, span_cnt,
                s_sc.spans, fn_te_lock, fn_te_unlock) ||
            span_cnt == 0u) {
            return;
        }

        // Non-destructively snapshot up to 64 unique dirty TileEntry* addresses
        static constexpr size_t kMaxEmgDirty = 64u;
        uintptr_t dirty_addrs[kMaxEmgDirty]{};
        size_t dirty_cnt = 0u;
        const uint32_t r0 = dirty_read_idx_.load(std::memory_order_acquire);
        const uint32_t w0 = dirty_write_idx_.load(std::memory_order_acquire);
        uint32_t r = (w0 - r0 > kDirtyRingSize) ? (w0 - kDirtyRingSize) : r0;
        while (r != w0 && dirty_cnt < kMaxEmgDirty) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(
                dirty_ring_[r & (kDirtyRingSize - 1u)].load(std::memory_order_acquire));
            ++r;
            if (addr < 0x10000ULL) continue;
            bool dup = false;
            for (size_t k = 0u; k < dirty_cnt; ++k) {
                if (dirty_addrs[k] == addr) { dup = true; break; }
            }
            if (!dup) dirty_addrs[dirty_cnt++] = addr;
        }
        if (dirty_cnt == 0u) return;

        history_util::ensure_directory_recursive(s_sc.dir);
        const ULONGLONG tick = GetTickCount64();
        std::swprintf(s_sc.file_path, MAX_PATH, L"%s\\crash_%u_%llu.ctem",
                      s_sc.dir, static_cast<unsigned>(pid), static_cast<unsigned long long>(tick));

        HANDLE fh = CreateFileW(s_sc.file_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh == INVALID_HANDLE_VALUE) return;

        history_util::CtemHeaderPod hdr{};
        hdr.magic         = history_util::kCtemMagic;
        hdr.version       = history_util::kCtemVersion;
        hdr.pid           = pid;
        std::memcpy(hdr.doc_id, s_sc.doc_id, sizeof(hdr.doc_id));
        hdr.checkpoint_id = cp_id;
        hdr.epoch_sec     = history_util::utc_now_epoch_sec();
        hdr.record_count  = 0u;
        hdr.header_crc32  = history_util::crc32_bytes(&hdr, offsetof(history_util::CtemHeaderPod, header_crc32));
        DWORD wr = 0u;
        (void)WriteFile(fh, &hdr, sizeof(hdr), &wr, nullptr);

        uint32_t written_recs = 0u;
        uint64_t total_bytes  = sizeof(hdr);
        for (size_t i = 0u; i < dirty_cnt; ++i) {
            const uintptr_t te_addr = dirty_addrs[i];
            const AuxState::PodOffscreenSpan* matched = nullptr;
            for (uint32_t s = 0u; s < span_cnt; ++s) {
                const auto& sp = s_sc.spans[s];
                if (te_addr >= sp.beg && te_addr < sp.end && ((te_addr - sp.beg) % 0x48u) == 0u) {
                    matched = &sp;
                    break;
                }
            }
            if (!matched) continue;

            const auto* te_ptr = reinterpret_cast<const uint8_t*>(te_addr);
            RawTileSnapshotPod tpod{};
            if (!read_tile_header_pod_seh(te_ptr, tpod)) continue;
            if (!tpod.is_empty && (tpod.raw_len == 0u || tpod.raw_len > history_util::kCtemMaxTileBytes)) {
                continue;
            }
            const uint32_t payload_len = tpod.is_empty ? 0u : tpod.raw_len;
            if (total_bytes + sizeof(history_util::CtemRecordPod) + payload_len > history_util::kCtemMaxFileBytes) {
                break;
            }
            if (payload_len > 0u) {
                if (!copy_tile_pixels_from_te_seh(
                        te_ptr, tpod.handle, s_sc.tile_buf, payload_len, fn_te_lock, fn_te_unlock)) {
                    continue;
                }
            }

            const uint32_t span_tiles = static_cast<uint32_t>((matched->end - matched->beg) / 0x48u);
            const uint32_t eff_tx = (matched->tiles_x > 0u) ? matched->tiles_x : std::max<uint32_t>(1u, span_tiles);
            const uint32_t eff_ty = (matched->tiles_y > 0u) ? matched->tiles_y : ((span_tiles + eff_tx - 1u) / eff_tx);

            history_util::CtemRecordPod rec{};
            std::memcpy(rec.uuid16, matched->uuid16, 16u);
            rec.is_mask       = matched->is_mask ? 1u : 0u;
            rec.tiles_x       = eff_tx;
            rec.tiles_y       = eff_ty;
            rec.tile_idx      = static_cast<uint32_t>((te_addr - matched->beg) / 0x48u);
            rec.tile_w        = tpod.width;
            rec.tile_h        = tpod.height;
            rec.raw_len       = payload_len;
            rec.payload_crc32 = (payload_len > 0u)
                ? history_util::crc32_bytes(s_sc.tile_buf, payload_len)
                : 0u;

            DWORD rwr = 0u;
            if (!WriteFile(fh, &rec, sizeof(rec), &rwr, nullptr) || rwr != sizeof(rec)) break;
            if (payload_len > 0u) {
                DWORD pwr = 0u;
                if (!WriteFile(fh, s_sc.tile_buf, payload_len, &pwr, nullptr) || pwr != payload_len) break;
            }
            total_bytes += sizeof(rec) + payload_len;
            ++written_recs;
        }

        if (written_recs > 0u) {
            LARGE_INTEGER zero{};
            if (SetFilePointerEx(fh, zero, nullptr, FILE_BEGIN)) {
                hdr.record_count = written_recs;
                hdr.header_crc32 = history_util::crc32_bytes(
                    &hdr, offsetof(history_util::CtemHeaderPod, header_crc32));
                DWORD hwr = 0u;
                (void)WriteFile(fh, &hdr, sizeof(hdr), &hwr, nullptr);
            }
            FlushFileBuffers(fh);
            CloseHandle(fh);
        } else {
            CloseHandle(fh);
            DeleteFileW(s_sc.file_path);
        }

        if (crash_file && crash_file != INVALID_HANDLE_VALUE) {
            char msg[128]{};
            const int n = std::snprintf(msg, sizeof(msg),
                "[emergency_sidecar] flushed %u tile(s)\r\n", static_cast<unsigned>(written_recs));
            if (n > 0) {
                DWORD cwr = 0u;
                (void)WriteFile(crash_file, msg, static_cast<DWORD>(n), &cwr, nullptr);
            }
        }
    }

    void shutdown(bool process_terminating = false) {
        if (auto ax = try_get_aux()) {
            ax->worker_restart_due.store(false, std::memory_order_release);
            ax->shutting_down.store(true, std::memory_order_release);
        }
        stop_worker_.store(true, std::memory_order_release);
        if (wake_event_) SetEvent(wake_event_);
        const bool clean_ok = !FatalCrashLatch::is_fatal_crash_cross_gen();
        if (process_terminating) {
            // Under Windows Loader Lock (ExitProcess), background threads are already terminated by OS:
            // NEVER block in WaitForSingleObject or call DestroyWindow! Just record clean_exit=1 safely.
            if (clean_ok) mark_clean_exit_fast();
            if (auto ax = try_get_aux()) {
                AuxState* expected = ax.get();
                s_emergency_active_aux_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            }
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
            KillTimer(mh, kTimerIdleBackup);
            KillTimer(mh, kTimerDeferredPreview);
            KillTimer(mh, kTimerWorkerRestart);
            DestroyWindow(mh);
        }
        if (auto ax = try_get_aux()) {
            AuxState* expected = ax.get();
            s_emergency_active_aux_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            ax->preview_host_cbs = {};
            release_tier2_offscreen(ax.get());
            release_all_mip_refs(ax.get());
        }
        store_.close(clean_ok);
        ready_.store(false, std::memory_order_release);
        palette_host_.shutdown();
        erase_aux();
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
        bind_runtime_symbols(exe_base);
        configure_palette_host(exe_base);
        palette_host_.hot_upgrade_from_env();

        if (!is_ready()) return;

        // Upgrade already-open Generation 0 history.db cleanly for per-commit preview & layer-tree storage
        store_.ensure_preview_schema();
        store_.ensure_layer_tree_schema();

        // Hot-reload upgrade: migrate Gen 0's hidden message window WndProc AND background
        // worker thread onto THIS generation's code so updated timers/WAL/metadata logic runs live!
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && IsWindow(mh)) {
            if (GetWindowThreadProcessId(mh, nullptr) == GetCurrentThreadId()) {
                SetWindowLongPtrW(mh, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
                SetWindowLongPtrW(mh, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&RunningFileHistoryEngine::msg_wnd_proc));
            }
        } else {
            ensure_msg_window_on_ui_thread();
        }

        // Stop previous generation's worker cleanly and respawn on THIS generation's worker_proc
        restart_worker(4000u);

        // The pair may come from an older version that could mix up two drawings: passing it through the setter drops a
        // path that belongs to another drawing.
        {
            auto ax = get_aux();
            std::lock_guard<std::mutex> lk(state_mtx_);
            set_active_document_locked(ax.get(), active_doc_.id(), active_doc_.path());
        }

        // Re-extract layer ExternalIDs from stored checkpoints (recovering from old _PW_ID bug!)
        // and immediately index the currently active canvas layer tree.
        enqueue_layer_map_bootstrap();
        try_index_active_canvas_on_ui_thread();
    }

    // Diagnostic / unit-test hooks (zero ABI impact; unused in production CSP)
    void set_test_hooks(
        uint64_t             mock_cm_vtable,
        TileHandleLockFn     mock_tile_lock,
        TileHandleUnlockFn   mock_tile_unlock,
        HistoryIdleTriggerFn mock_idle_cb  = nullptr,
        void*                mock_idle_ctx = nullptr
    ) noexcept {
        if (mock_cm_vtable != 0) canvas_model_vtable_ = mock_cm_vtable;
        fn_tile_lock_   = mock_tile_lock;
        fn_tile_unlock_ = mock_tile_unlock;
        auto ax = get_aux();
        ax->test_mode.store(true, std::memory_order_release);
        ax->fn_te_lock_read   = nullptr;
        ax->fn_te_unlock_read = nullptr;
        ax->test_idle_cb      = mock_idle_cb;
        ax->test_idle_ctx     = mock_idle_ctx;
    }

    void set_test_tile_entry_read_hooks(TileEntryLockReadFn mock_te_lock, TileEntryUnlockReadFn mock_te_unlock) noexcept {
        auto ax = get_aux();
        ax->fn_te_lock_read   = mock_te_lock;
        ax->fn_te_unlock_read = mock_te_unlock;
    }

    void set_test_pen_down(bool down) noexcept {
        get_aux()->test_sim_pen_down.store(down, std::memory_order_release);
    }

    void flush_dirty_tiles_for_test() { flush_dirty_tiles_on_ui_thread(); }
    bool restart_worker_for_test(DWORD wait_ms) { return restart_worker(wait_ms); }
    void ensure_msg_window_for_test() { ensure_msg_window_on_ui_thread(); }
    bool worker_restart_due_for_test() {
        const auto ax = try_get_aux();
        return ax && ax->worker_restart_due.load(std::memory_order_acquire);
    }

    // Runs the idle backup as if enough edits and enough quiet time had passed.
    void run_idle_backup_for_test() {
        auto ax = get_aux();
        ax->commits_since_cp.store(25u, std::memory_order_relaxed);
        ax->last_idle_trigger_ms.store(0ULL, std::memory_order_relaxed);
        ax->last_idle_trigger_edit_tick.store(0ULL, std::memory_order_relaxed);
        last_edit_tick_.store(1ULL, std::memory_order_relaxed);
        on_idle_backup_timer_on_ui_thread();
    }

    void get_active_document_for_test(std::string& out_id, std::wstring& out_path) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        out_id   = active_doc_.id();
        out_path = active_doc_.path();
    }

    void wait_for_bg_idle_for_test(uint32_t timeout_ms = 5000) noexcept {
        const uint64_t t0 = GetTickCount64();
        while (GetTickCount64() - t0 < timeout_ms) {
            bool empty = false;
            {
                std::lock_guard<std::mutex> lk(bg_mtx_);
                empty = bg_queue_.empty();
            }
            auto ax = try_get_aux();
            const bool busy = ax && ax->bg_executing.load(std::memory_order_acquire);
            if (empty && !busy) return;
            Sleep(10);
        }
    }

    void format_diag_line(char* buf, size_t cap) noexcept {
        if (!buf || cap == 0u) return;
        auto ax = try_get_aux();
        size_t n_spans = 0, n_docs = 0, n_ext_first = 0;
        std::string mem_u = "-", db_u = "-", act_doc = "-";
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            const bool use_pod = ax && !ax->pod_spans.empty();
            n_spans = use_pod ? ax->pod_spans.size() : offscreen_spans_.size();
            n_docs  = doc_layer_ext_map_.size();
            if (use_pod) {
                char hex[33]{};
                uuid16_to_ascii_hex_buf(ax->pod_spans[0].uuid16, hex);
                mem_u.assign(hex, 32u);
            } else if (!offscreen_spans_.empty()) {
                mem_u = offscreen_spans_[0].layer_uuid_hex;
            }
            if (!active_doc_.id().empty()) act_doc = active_doc_.id();
            auto it = !active_doc_.id().empty() ? doc_layer_ext_map_.find(active_doc_.id()) : doc_layer_ext_map_.begin();
            if (it == doc_layer_ext_map_.end()) it = doc_layer_ext_map_.begin();
            if (it != doc_layer_ext_map_.end()) {
                n_ext_first = it->second.size();
                if (!it->second.empty()) db_u = it->second.begin()->first;
            }
        }
        const uint32_t u_in   = ax ? ax->diag_undo_in.load(std::memory_order_relaxed) : 0u;
        const uint32_t vt_m   = ax ? ax->diag_vt_miss.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_in   = ax ? ax->diag_flush_in.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_nd   = ax ? ax->diag_flush_nodoc.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_em   = ax ? ax->diag_flush_empty.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_nm   = ax ? ax->diag_flush_nomap.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_lv   = ax ? ax->diag_flush_live_tiles.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_ms   = ax ? ax->diag_flush_miss_te.load(std::memory_order_relaxed) : 0u;
        const uint32_t f_eq   = ax ? ax->diag_flush_enq.load(std::memory_order_relaxed) : 0u;
        const uint32_t cp_fl  = ax ? ax->diag_tile_copy_fail.load(std::memory_order_relaxed) : 0u;
        const uint32_t id_f   = ax ? ax->diag_idle_fire.load(std::memory_order_relaxed) : 0u;
        const uint32_t id_b   = ax ? ax->diag_idle_busy.load(std::memory_order_relaxed) : 0u;
        const uint32_t id_n   = ax ? ax->diag_idle_noneed.load(std::memory_order_relaxed) : 0u;
        const uint32_t id_d   = ax ? ax->diag_idle_disp.load(std::memory_order_relaxed) : 0u;
        const uint32_t fl_lu  = ax ? ax->diag_last_flush_us.load(std::memory_order_relaxed) : 0u;
        const uint32_t fl_mu  = ax ? ax->diag_max_flush_us.load(std::memory_order_relaxed) : 0u;
        const uint32_t fl_yd  = ax ? ax->diag_yields.load(std::memory_order_relaxed) : 0u;
        const uint32_t bg_cp  = ax ? ax->diag_bg_compacts.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_ok  = ax ? ax->diag_prev_ok.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_tl  = ax ? ax->diag_prev_tiles.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_us  = ax ? ax->diag_prev_last_us.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_fl  = ax ? ax->diag_prev_fail.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_fm  = ax ? ax->diag_prev_fail_mask.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_t1  = ax ? ax->diag_prev_tier1_ok.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_t2  = ax ? ax->diag_prev_tier2_ok.load(std::memory_order_relaxed) : 0u;
        const uint32_t pv_pr  = ax ? ax->diag_prev_partial_reject.load(std::memory_order_relaxed) : 0u;
        const uint32_t tr_cmt = ax ? ax->diag_tree_commits.load(std::memory_order_relaxed) : 0u;
        const uint32_t tr_cow = ax ? ax->diag_cow_seeded.load(std::memory_order_relaxed) : 0u;
        const uint32_t tr_fsk = ax ? ax->diag_folder_spans_skipped.load(std::memory_order_relaxed) : 0u;
        const uint32_t tr_reb = ax ? ax->diag_compact_rebased.load(std::memory_order_relaxed) : 0u;
        const uint32_t tr_us  = ax ? ax->diag_tree_capture_us_max.load(std::memory_order_relaxed) : 0u;
        const uint32_t ev_id  = ax ? ax->evt_save_rec_imm : 0u;
        const uint64_t vt_rel = (ax && ax->diag_last_vt_seen.load(std::memory_order_relaxed) > reinterpret_cast<uint64_t>(exe_base_))
            ? (ax->diag_last_vt_seen.load(std::memory_order_relaxed) - reinterpret_cast<uint64_t>(exe_base_)) : 0ULL;
        const uint64_t cm_rel = (canvas_model_vtable_ > reinterpret_cast<uint64_t>(exe_base_))
            ? (canvas_model_vtable_ - reinterpret_cast<uint64_t>(exe_base_)) : 0ULL;
        std::snprintf(
            buf, cap,
            "undo=%u vt_miss=%u(seen=0x%llX exp=0x%llX) flush(in=%u nodoc=%u empty=%u nomap=%u live=%u miss=%u cfail=%u enq=%u us=%u/%u yld=%u) "
            "prev(ok=%u t1=%u t2=%u prej=%u tiles=%u us=%u fail=%u fmask=0x%X) "
            "idle(fire=%u busy=%u noneed=%u bg_cmp=%u sync_disp=%u evt=0x%X) tree(cmt=%u cow=%u fskip=%u rebase=%u cap_us=%u) spans=%zu docs=%zu ext=%zu act=%s mem_u=%.16s db_u=%.16s",
            u_in, vt_m, static_cast<unsigned long long>(vt_rel), static_cast<unsigned long long>(cm_rel),
            f_in, f_nd, f_em, f_nm, f_lv, f_ms, cp_fl, f_eq, fl_lu, fl_mu, fl_yd,
            pv_ok, pv_t1, pv_t2, pv_pr, pv_tl, pv_us, pv_fl, pv_fm,
            id_f, id_b, id_n, bg_cp, id_d, ev_id,
            tr_cmt, tr_cow, tr_fsk, tr_reb, tr_us,
            n_spans, n_docs, n_ext_first, act_doc.c_str(), mem_u.c_str(), db_u.c_str());
    }

    // Ultra-fast (~25 ns) CanvasViewRenderer::Paint observer: records a safe weak_ptr to each
    // document's CanvasMipChain and LayerManager (keyed by root PWLayer*) so
    // flush_dirty_tiles_on_ui_thread() can snapshot complete full-canvas thumbnails with ZERO draw-time cost!
    void on_canvas_view_painted(const void* canvas_view_renderer, const void* canvas_dc, uint64_t content_gen) noexcept {
        if (!canvas_view_renderer || !canvas_dc || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        const uint8_t* root_ptr  = nullptr;
        void*          lm_px     = nullptr;
        void*          lm_ctrl   = nullptr;
        void*          mc_px     = nullptr;
        void*          mc_ctrl   = nullptr;
        int32_t        mip_lvl   = 0;
        int64_t        view_area = 0;
        if (!extract_renderer_mip_info_seh(
                canvas_view_renderer, canvas_dc, root_ptr, lm_px, lm_ctrl, mc_px, mc_ctrl, mip_lvl, view_area)) {
            return;
        }
        auto ax = try_get_aux();
        if (!ax) return;

        void* old_mc_ctrl_to_release = nullptr;
        void* old_lm_ctrl_to_release = nullptr;
        const uint64_t now_ms = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(ax->mip_mtx);
            auto& entry = ax->mip_refs[root_ptr];

            // Track LayerManager weak ref for Tier-2 single-shot direct composite
            if (lm_px && lm_ctrl && (entry.lm_px != lm_px || entry.lm_ctrl != lm_ctrl)) {
                if (acquire_weak_ctrl_seh(lm_ctrl)) {
                    old_lm_ctrl_to_release = entry.lm_ctrl;
                    entry.lm_px   = lm_px;
                    entry.lm_ctrl = lm_ctrl;
                }
            }

            // Dynamic view-area classification (RC6): largest viewport for this root_layer is main_mip,
            // smaller viewport (Navigator / Sub View) is nav_mip — never misclassifies large 4K Navigators!
            MipChainWeakSlot* slot = nullptr;
            if (entry.main_mip.px == mc_px && entry.main_mip.ctrl == mc_ctrl) {
                slot = &entry.main_mip;
                if (view_area > 0) slot->view_area = view_area;
            } else if (entry.nav_mip.px == mc_px && entry.nav_mip.ctrl == mc_ctrl) {
                slot = &entry.nav_mip;
                if (view_area > 0) slot->view_area = view_area;
                if (entry.main_mip.px && entry.nav_mip.view_area > entry.main_mip.view_area) {
                    std::swap(entry.main_mip, entry.nav_mip);
                    slot = &entry.main_mip;
                }
            } else if (!entry.main_mip.px) {
                slot = &entry.main_mip;
            } else if (view_area > entry.main_mip.view_area && entry.main_mip.view_area > 0) {
                // New larger view is the main canvas: demote previous main_mip into nav_mip!
                if (acquire_weak_ctrl_seh(mc_ctrl)) {
                    old_mc_ctrl_to_release = entry.nav_mip.ctrl;
                    entry.nav_mip = entry.main_mip;
                    entry.main_mip = {};
                    entry.main_mip.px        = mc_px;
                    entry.main_mip.ctrl      = mc_ctrl;
                    entry.main_mip.view_area = view_area;
                    slot = &entry.main_mip;
                } else {
                    slot = nullptr;
                }
            } else {
                slot = &entry.nav_mip;
            }

            if (slot) {
                if (slot->px != mc_px || slot->ctrl != mc_ctrl) {
                    if (acquire_weak_ctrl_seh(mc_ctrl)) {
                        old_mc_ctrl_to_release = slot->ctrl;
                        slot->px   = mc_px;
                        slot->ctrl = mc_ctrl;
                    } else {
                        slot = nullptr;
                    }
                }
            }
            if (slot) {
                slot->mip_lvl       = mip_lvl;
                slot->paint_gen     = content_gen;
                slot->paint_tick_ms = now_ms;
                if (view_area > 0) slot->view_area = view_area;
            }
        }
        if (old_mc_ctrl_to_release) {
            release_weak_ctrl_seh(old_mc_ctrl_to_release);
        }
        if (old_lm_ctrl_to_release) {
            release_weak_ctrl_seh(old_lm_ctrl_to_release);
        }
    }

    void on_canvas_model_destroyed(const void* canvas_model) noexcept {
        if (!canvas_model) return;
        const uint8_t* root_ptr = get_root_layer_from_canvas_model_seh(canvas_model);
        if (!root_ptr) return;
        auto ax = try_get_aux();
        if (!ax) return;
        void* rel1 = nullptr;
        void* rel2 = nullptr;
        void* rel3 = nullptr;
        {
            std::lock_guard<std::mutex> lk(ax->mip_mtx);
            auto it = ax->mip_refs.find(root_ptr);
            if (it != ax->mip_refs.end()) {
                rel1 = it->second.main_mip.ctrl;
                rel2 = it->second.nav_mip.ctrl;
                rel3 = it->second.lm_ctrl;
                ax->mip_refs.erase(it);
            }
        }
        if (rel1) release_weak_ctrl_seh(rel1);
        if (rel2) release_weak_ctrl_seh(rel2);
        if (rel3) release_weak_ctrl_seh(rel3);
    }

    // Headless unit-test helpers for Two-Tier Full-Canvas Preview Capture (RC1–RC8)
    void test_set_last_edit_tick(uint64_t tick_ms) noexcept {
        last_edit_tick_.store(tick_ms, std::memory_order_release);
    }

    void test_bind_preview_symbols(
        GetMipLevelFn   fn_get_mip_lvl,
        AccCtorFn       fn_acc_ctor,
        AccDtorFn       fn_acc_dtor,
        AccLockRectFn   fn_acc_lock_rect,
        AccSeekFn       fn_acc_seek,
        AccPtrFn        fn_acc_rgb_ptr,
        AccPtrFn        fn_acc_alpha_ptr,
        AccIntFn        fn_acc_rgb_str,
        AccIntFn        fn_acc_alpha_str,
        AccIntFn        fn_acc_rgb_bpp,
        AccIntFn        fn_acc_alpha_bpp,
        PWOffCreateFn   fn_off_create     = nullptr,
        PWOffInitRgbaFn fn_off_init_rgba  = nullptr,
        Void1Fn         fn_layer_ren_ctor = nullptr,
        Void1Fn         fn_layer_ren_dtor = nullptr,
        Void1Fn         fn_blk_ren_ctor   = nullptr,
        Void1Fn         fn_blk_ren_dtor   = nullptr
    ) noexcept {
        auto ax = get_aux();
        ax->fn_get_mip_lvl    = fn_get_mip_lvl;
        ax->fn_acc_ctor       = fn_acc_ctor;
        ax->fn_acc_dtor       = fn_acc_dtor;
        ax->fn_acc_lock_rect  = fn_acc_lock_rect;
        ax->fn_acc_seek       = fn_acc_seek;
        ax->fn_acc_rgb_ptr    = fn_acc_rgb_ptr;
        ax->fn_acc_alpha_ptr  = fn_acc_alpha_ptr;
        ax->fn_acc_rgb_str    = fn_acc_rgb_str;
        ax->fn_acc_alpha_str  = fn_acc_alpha_str;
        ax->fn_acc_rgb_bpp    = fn_acc_rgb_bpp;
        ax->fn_acc_alpha_bpp  = fn_acc_alpha_bpp;
        ax->fn_off_create     = fn_off_create;
        ax->fn_off_init_rgba  = fn_off_init_rgba;
        ax->fn_layer_ren_ctor = fn_layer_ren_ctor;
        ax->fn_layer_ren_dtor = fn_layer_ren_dtor;
        ax->fn_blk_ren_ctor   = fn_blk_ren_ctor;
        ax->fn_blk_ren_dtor   = fn_blk_ren_dtor;
    }

    void test_register_mock_mip_refs(
        const uint8_t* root_layer,
        void*          lm_px,
        void*          lm_ctrl,
        void*          main_mc_px,
        void*          main_mc_ctrl,
        uint64_t       main_paint_tick_ms,
        int64_t        main_area,
        void*          nav_mc_px          = nullptr,
        void*          nav_mc_ctrl        = nullptr,
        uint64_t       nav_paint_tick_ms  = 0,
        int64_t        nav_area           = 0
    ) noexcept {
        auto ax = get_aux();
        std::lock_guard<std::mutex> lk(ax->mip_mtx);
        auto& entry = ax->mip_refs[root_layer];
        if (lm_ctrl) acquire_weak_ctrl_seh(lm_ctrl);
        entry.lm_px   = lm_px;
        entry.lm_ctrl = lm_ctrl;
        if (main_mc_ctrl) acquire_weak_ctrl_seh(main_mc_ctrl);
        entry.main_mip.px            = main_mc_px;
        entry.main_mip.ctrl          = main_mc_ctrl;
        entry.main_mip.paint_tick_ms = main_paint_tick_ms;
        entry.main_mip.view_area     = main_area;
        if (nav_mc_ctrl) acquire_weak_ctrl_seh(nav_mc_ctrl);
        entry.nav_mip.px             = nav_mc_px;
        entry.nav_mip.ctrl           = nav_mc_ctrl;
        entry.nav_mip.paint_tick_ms  = nav_paint_tick_ms;
        entry.nav_mip.view_area      = nav_area;
    }

    bool test_capture_live_preview_frame(
        const uint8_t*        root_layer,
        const std::string&    doc_id,
        std::vector<uint8_t>& out_bgra,
        int32_t&              out_w,
        int32_t&              out_h,
        int32_t&              out_canvas_w,
        int32_t&              out_canvas_h,
        uint32_t              budget_us = 50000u
    ) {
        out_bgra.clear();
        out_w = out_h = out_canvas_w = out_canvas_h = 0;
        auto ax = get_aux();
        const bool prev_tm = ax->test_mode.exchange(true, std::memory_order_acq_rel);
        PendingPreviewFrame pf{};
        const bool ok = capture_live_preview_frame_on_ui_thread(ax.get(), root_layer, doc_id, {}, pf, budget_us);
        ax->test_mode.store(prev_tm, std::memory_order_release);
        if (!ok) {
            return false;
        }
        out_w        = pf.w;
        out_h        = pf.h;
        out_canvas_w = pf.canvas_w;
        out_canvas_h = pf.canvas_h;
        out_bgra     = std::move(pf.bgra);
        return true;
    }

    bool test_hot_reload_base_preview_reseed(
        const std::string&    doc_id,
        int64_t               preloaded_cp_id,
        const std::string&    preloaded_uuid_hex,
        const std::string&    preloaded_ext_id,
        std::vector<uint8_t>& out_seeded_bgra,
        int32_t&              out_w,
        int32_t&              out_h
    ) {
        out_seeded_bgra.clear();
        out_w = out_h = 0;
        auto ax = get_aux();
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            doc_latest_cp_[doc_id] = preloaded_cp_id;
            doc_layer_ext_map_[doc_id][preloaded_uuid_hex] = { preloaded_ext_id, "" };
        }
        {
            std::lock_guard<std::mutex> plk(ax->prev_mtx);
            ax->doc_base_previews.erase(doc_id);
        }
        BgTask t{};
        t.kind = BgTask::Kind::LoadLayerMap;
        process_bg_task(t);
        std::lock_guard<std::mutex> plk(ax->prev_mtx);
        auto it = ax->doc_base_previews.find(doc_id);
        if (it == ax->doc_base_previews.end() || it->second.bgra.empty()) return false;
        out_w = it->second.w;
        out_h = it->second.h;
        out_seeded_bgra = it->second.bgra;
        return true;
    }

    bool test_run_compact_checkpoint(
        const std::string&  doc_id,
        const std::wstring& original_path,
        int64_t             base_cp_id,
        int64_t             target_cid,
        int64_t&            out_new_cp_id
    ) {
        out_new_cp_id = 0;
        auto ax = get_aux();
        ax->last_commit_id.store(target_cid, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            ax->last_commit_id_by_doc[doc_id] = target_cid;
        }
        BgTask t{};
        t.kind          = BgTask::Kind::CompactCheckpoint;
        t.doc_id        = doc_id;
        t.original_path = original_path;
        t.checkpoint_id = base_cp_id;
        process_bg_task(t);
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto it = doc_latest_cp_.find(doc_id);
        if (it != doc_latest_cp_.end() && it->second != base_cp_id) {
            out_new_cp_id = it->second;
            return true;
        }
        return false;
    }

    // Headless test helpers for PNG round-trip, PWOffscreen layout check & legacy delta-tile preview synthesis
    static bool read_offscreen_meta_for_test(
        const void* off, int32_t& out_w, int32_t& out_h, int32_t& out_tw, int32_t& out_th,
        int32_t& out_tiles_x, int32_t& out_tiles_y, int32_t& out_bpc, bool& out_unlocked
    ) noexcept {
        OffscreenMetaPod m{};
        if (!read_offscreen_meta_seh(off, m)) return false;
        out_w = m.w; out_h = m.h; out_tw = m.tw; out_th = m.th;
        out_tiles_x = m.tiles_x; out_tiles_y = m.tiles_y; out_bpc = m.bpc; out_unlocked = m.unlocked;
        return true;
    }

    static bool encode_bgra_to_png_for_test(const uint8_t* bgra, int32_t w, int32_t h, std::vector<uint8_t>& out_png) noexcept {
        return encode_bgra_to_png_bytes(bgra, w, h, out_png);
    }

    static bool decode_png_to_bgra_for_test(
        const uint8_t* png_bytes, size_t png_len, int max_w, int max_h,
        std::vector<uint8_t>& out_bgra, int& out_w, int& out_h, int& out_orig_w, int& out_orig_h
    ) noexcept {
        return decode_png_to_bgra_pixels(png_bytes, png_len, max_w, max_h, out_bgra, out_w, out_h, out_orig_w, out_orig_h);
    }

    static bool synthesize_legacy_commit_preview_for_test(
        const HistoryJournalStore& store,
        const std::string&         doc_id,
        int64_t                    commit_id,
        int64_t                    checkpoint_id,
        int                        max_w,
        int                        max_h,
        std::vector<uint8_t>&      out_bgra,
        int&                       out_w,
        int&                       out_h,
        int&                       out_canvas_w,
        int&                       out_canvas_h
    ) {
        return synthesize_legacy_commit_preview_bgra(
            store, doc_id, commit_id, checkpoint_id, max_w, max_h,
            out_bgra, out_w, out_h, out_canvas_w, out_canvas_h
        );
    }

    uint64_t store_mutation_seq() const noexcept {
        auto ax = try_get_aux();
        return ax ? ax->store_mutation_seq.load(std::memory_order_acquire) : 0ULL;
    }

    // Start of the file name of a recovered or restored copy.
    static std::wstring recovered_copy_stem(const std::wstring& display_name) {
        return history_util::strip_extension(display_name.empty() ? std::wstring(history_util::kUnknownDrawingName) : display_name);
    }

    static bool is_clip_finalized_public(const std::wstring& clip_path) noexcept {
        return is_clip_finalized_with_sqli(clip_path);
    }

    // End-to-end regression test helper: verifies that strokes on a brand-new unmapped layer
    // (absent from the base .clip checkpoint) are captured invisibly in WAL within <= 2ms UI budget,
    // one-time seeded for pre-existing tiles, synthesized into a verify_clip_file-valid .clip on
    // reconstruction, and auto-promoted without duplicate layers on subsequent compactions!
    bool test_live_unmapped_layer_backup_flow(
        const std::wstring& base_clip,
        const std::string&  doc_id,
        const std::string&  existing_uuid_hex,
        const std::string&  new_uuid_hex,
        const std::wstring& out_rec_clip,
        const std::wstring& out_rec_clip2,
        std::string&        out_err
    ) {
        out_err.clear();
        if (!is_ready()) { out_err = "engine not ready"; return false; }

        const int64_t cp1 = store_.register_checkpoint(doc_id, base_clip, base_clip, "save", 100);
        if (cp1 <= 0) { out_err = "register_checkpoint failed"; return false; }

        ClipMetadata meta{};
        if (!extract_clip_metadata(base_clip, meta) || meta.layers.empty()) {
            out_err = "extract_clip_metadata failed";
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            std::unordered_map<std::string, std::pair<std::string, std::string>> m;
            for (const auto& r : meta.layers) m[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
            doc_latest_cp_[doc_id]     = cp1;
            doc_layer_ext_map_[doc_id] = std::move(m);
            populate_base_grid_locked(get_aux().get(), doc_id, meta.layers);
            set_active_document_locked(get_aux().get(), doc_id, base_clip);
            get_aux()->doc_map_epoch.fetch_add(1, std::memory_order_release);
        }

        // Build synthetic 2-layer CSP PWLayer tree: existing Layer A + brand-new unmapped Layer B
        auto parse_hex16 = [](const std::string& h, uint8_t out16[16]) {
            auto nib = [](char c) -> uint8_t {
                if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + c - 'A');
                if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + c - 'a');
                return 0u;
            };
            for (int i = 0; i < 16; ++i) {
                out16[i] = static_cast<uint8_t>((nib(h[i * 2]) << 4) | nib(h[i * 2 + 1]));
            }
        };

        const uint32_t tw = 64u, th = 64u, raw_len = tw * th * 5u;
        std::vector<uint8_t> pix_t0(raw_len, 0x33u);
        std::vector<uint8_t> pix_t3(raw_len, 0x77u);
        std::vector<uint8_t> pix_t3_v2(raw_len, 0xCCu);

        alignas(16) uint8_t tes_a[4 * 0x48]{};
        alignas(16) uint8_t tes_b[4 * 0x48]{};
        auto init_te = [&](uint8_t* te, uint8_t* pix) {
            *reinterpret_cast<uint32_t*>(te + 0x08) = raw_len;
            *reinterpret_cast<uint32_t*>(te + 0x0C) = tw;
            *reinterpret_cast<uint32_t*>(te + 0x10) = th;
            *reinterpret_cast<uint32_t*>(te + 0x14) = 0x10000000u;
            *reinterpret_cast<void**>(te + 0x38)    = pix;
        };
        for (int i = 0; i < 4; ++i) {
            init_te(tes_a + i * 0x48, nullptr);
            init_te(tes_b + i * 0x48, nullptr);
        }
        init_te(tes_b + 0 * 0x48, pix_t0.data()); // pre-existing tile on new layer!
        init_te(tes_b + 3 * 0x48, pix_t3.data()); // newly drawn tile on new layer!

        // Wire mock TileHandle::Lock/Unlock returning the raw pointer stored at *(te + 0x38)
        set_test_hooks(
            0x12345678ULL,
            [](void* slot, int32_t) -> uint8_t* { return slot ? *reinterpret_cast<uint8_t**>(slot) : nullptr; },
            [](void*) {}
        );
        set_test_pen_down(false);

        struct SynOff { alignas(16) uint8_t b[0x120]{}; };
        struct SynLvl { alignas(16) uint8_t b[0x80]{}; };
        struct SynMip { alignas(16) uint8_t b[0x80]{}; BoostSharedPtr sp{}; };
        struct SynLay { alignas(16) uint8_t b[0x260]{}; std::vector<BoostSharedPtr> ch; };
        SynLay root{}, la{}, lb{};
        SynMip ma{}, mb{};
        SynLvl lva{}, lvb{};
        SynOff osa{}, osb{};
        auto wire = [](SynMip& m, SynLvl& lv, SynOff& os, uint8_t* tes, uint32_t cnt) {
            *reinterpret_cast<uintptr_t*>(os.b + 0x100) = reinterpret_cast<uintptr_t>(tes);
            *reinterpret_cast<uintptr_t*>(os.b + 0x108) = reinterpret_cast<uintptr_t>(tes + cnt * 0x48u);
            *reinterpret_cast<uint32_t*>(os.b + 0x90)   = 2u;
            *reinterpret_cast<uint32_t*>(os.b + 0x94)   = 2u;
            *reinterpret_cast<const uint8_t**>(lv.b + 0x68) = os.b;
            m.sp.ptr = lv.b;
            *reinterpret_cast<const BoostSharedPtr**>(m.b + 0x68) = &m.sp;
            *reinterpret_cast<const BoostSharedPtr**>(m.b + 0x70) = &m.sp + 1;
        };
        wire(ma, lva, osa, tes_a, 4u);
        wire(mb, lvb, osb, tes_b, 4u);
        parse_hex16(existing_uuid_hex, la.b + g_csp_structs.pwlayer_uuid_lo);
        parse_hex16(new_uuid_hex,      lb.b + g_csp_structs.pwlayer_uuid_lo);
        *reinterpret_cast<const uint8_t**>(la.b + 0xB8) = ma.b;
        *reinterpret_cast<const uint8_t**>(lb.b + 0xB8) = mb.b;
        root.ch.push_back(BoostSharedPtr{ la.b, nullptr });
        root.ch.push_back(BoostSharedPtr{ lb.b, nullptr });
        *reinterpret_cast<const BoostSharedPtr**>(root.b + g_csp_structs.pwlayer_children_beg) = root.ch.data();
        *reinterpret_cast<const BoostSharedPtr**>(root.b + g_csp_structs.pwlayer_children_end) = root.ch.data() + root.ch.size();

        index_layer_tree_from_root(root.b);

        // Simulate stroke on tile #3 of the brand-new unmapped Layer B
        on_tile_lock_write(tes_b + 3 * 0x48);
        flush_dirty_tiles_on_ui_thread();
        // Second micro-slice drains the seeded pre-existing tile #0 of Layer B!
        flush_dirty_tiles_on_ui_thread();
        wait_for_bg_idle_for_test(5000u);

        auto ax = get_aux();
        if (ax->diag_flush_enq.load() < 1u || ax->diag_flush_live_tiles.load() < 2u ||
            ax->diag_flush_nomap.load() != 0u || ax->diag_idle_disp.load() != 0u) {
            out_err = "unexpected flush diag counters for unmapped live layer";
            return false;
        }
        const int64_t latest_cid = ax->last_commit_id.load(std::memory_order_acquire);
        if (latest_cid <= 0) { out_err = "no WAL commit written for new layer"; return false; }

        // Reconstruct .clip -> must synthesize Layer B with BOTH tile #0 and tile #3 bit-exact!
        if (!store_.reconstruct_snapshot_to_clip(doc_id, latest_cid, cp1, out_rec_clip, out_err)) {
            return false;
        }
        if (!verify_clip_file(out_rec_clip, out_err, true)) {
            return false;
        }
        const auto maps1 = extract_layer_external_ids_from_clip(out_rec_clip);
        std::string synth_ext;
        for (const auto& r : maps1) {
            if (r.layer_uuid_hex == new_uuid_hex) synth_ext = r.render_ext_id;
        }
        if (maps1.size() != 2u || synth_ext.size() != 40u) {
            out_err = "synthesized layer missing from reconstructed .clip";
            return false;
        }

        // Verify bit-exact tile #0 and tile #3 inside synthesized CHNKExta!
        auto verify_tile_pixels = [&](const std::wstring& clip_p, const std::string& eid, uint32_t tidx, const std::vector<uint8_t>& expect) -> bool {
            std::vector<uint8_t> raw;
            if (!read_file_bytes(clip_p, raw)) return false;
            uint64_t pos = 24u;
            while (pos + 16u <= raw.size()) {
                const uint64_t bl = clip_be::read64(raw.data() + pos + 8);
                if (std::memcmp(raw.data() + pos, "CHNKExta", 8) == 0 && bl >= 56u &&
                    std::memcmp(raw.data() + pos + 24, eid.data(), 40u) == 0) {
                    const uint64_t pl = clip_be::read64(raw.data() + pos + 64);
                    ClipBlockData bd{};
                    std::string perr;
                    if (!parse_offscreen_block_data(raw.data() + pos + 72, static_cast<size_t>(pl), bd, perr)) return false;
                    if (tidx >= bd.tiles.size() || bd.tiles[tidx].has_data == 0u) return false;
                    std::vector<uint8_t> dec;
                    if (!decode_tile_zlib_blob(bd.tiles[tidx].compressed_blob, expect.size(), dec, perr)) return false;
                    return dec == expect;
                }
                pos += 16u + bl;
            }
            return false;
        };
        if (!verify_tile_pixels(out_rec_clip, synth_ext, 0u, pix_t0) ||
            !verify_tile_pixels(out_rec_clip, synth_ext, 3u, pix_t3)) {
            out_err = "synthesized layer tile pixels mismatch";
            return false;
        }

        // Verify auto-promotion: splicing another "live:<new_uuid>:r:2x2" override onto out_rec_clip
        // must update synth_ext in-place with ZERO duplicate layer created!
        ClipTileOverride ov2{};
        ov2.tile_index = 3u;
        ov2.width      = tw;
        ov2.height     = th;
        ov2.raw_len    = raw_len;
        ov2.is_empty   = false;
        ov2.raw_pixels = pix_t3_v2;
        std::unordered_map<std::string, std::vector<ClipTileOverride>> ov_map;
        ov_map[make_live_layer_external_key(new_uuid_hex, false, 2u, 2u)] = { ov2 };
        if (!splice_clip_tiles(out_rec_clip, out_rec_clip2, ov_map, out_err)) {
            return false;
        }
        const auto maps2 = extract_layer_external_ids_from_clip(out_rec_clip2);
        if (maps2.size() != 2u || !verify_tile_pixels(out_rec_clip2, synth_ext, 3u, pix_t3_v2)) {
            out_err = "auto-promotion failed or created duplicate layer";
            return false;
        }
        return true;
    }

    // Regression test helper (Issue #13): seeds N synthetic docs x M layers and measures cold + cached
    // zero-copy resolve_matching_doc_id_locked() latency without touching any live CSP state.
    bool test_zero_copy_doc_resolve(
        size_t      num_docs,
        size_t      layers_per_doc,
        size_t      target_doc_idx,
        std::string& out_doc_id,
        int64_t&     out_cp_id,
        uint32_t&    out_cold_us,
        uint32_t&    out_cached_us
    ) {
        auto ax = get_aux();
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            offscreen_spans_.clear();
            ax->pod_spans.clear();
            doc_latest_cp_.clear();
            doc_layer_ext_map_.clear();
            set_active_document_locked(ax.get(), {}, {});

            for (size_t d = 0; d < num_docs; ++d) {
                const std::string did = "doc_" + std::to_string(d);
                doc_latest_cp_[did] = static_cast<int64_t>(d + 100u);
                auto& m = doc_layer_ext_map_[did];
                m.reserve(layers_per_doc);
                for (size_t l = 0; l < layers_per_doc; ++l) {
                    char uuid[36]{};
                    std::snprintf(uuid, sizeof(uuid), "%08X%08X%08X%08X",
                                  static_cast<unsigned>(d + 1u), static_cast<unsigned>(l + 1u),
                                  0xA5A50001u, static_cast<unsigned>((d << 16) ^ l));
                    std::string ext(40u, '0');
                    std::snprintf(ext.data(), 17u, "%08X%08X", static_cast<unsigned>(d + 1u), static_cast<unsigned>(l + 1u));
                    m[uuid] = { ext, std::string() };
                    if (d == target_doc_idx) {
                        OffscreenSpan sp{};
                        sp.beg = 0x10000000ULL + static_cast<uintptr_t>(l) * 0x1000ULL;
                        sp.end = sp.beg + 16u * 0x48u;
                        sp.layer_uuid_hex = uuid;
                        sp.tiles_x = 4u;
                        offscreen_spans_.push_back(std::move(sp));
                    }
                }
            }
            ax->doc_map_epoch.fetch_add(1, std::memory_order_release);
        }

        LARGE_INTEGER freq{}, t0{}, t1{}, t2{};
        QueryPerformanceFrequency(&freq);
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            QueryPerformanceCounter(&t0);
            resolve_matching_doc_id_locked(ax.get(), out_doc_id, out_cp_id);
            QueryPerformanceCounter(&t1);
            resolve_matching_doc_id_locked(ax.get(), out_doc_id, out_cp_id);
            QueryPerformanceCounter(&t2);
        }
        out_cold_us   = (freq.QuadPart > 0) ? static_cast<uint32_t>(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart) : 0u;
        out_cached_us = (freq.QuadPart > 0) ? static_cast<uint32_t>(((t2.QuadPart - t1.QuadPart) * 1000000LL) / freq.QuadPart) : 0u;
        return !out_doc_id.empty() && out_cp_id > 0;
    }

    // Unit-test parity & microbenchmark: builds a synthetic multi-depth CSP PWLayer tree
    // and proves zero-alloc single-SEH iterative POD walk matches legacy recursive std::string walk
    // bit-for-bit across all spans, UUIDs, topology hash, and layer count!
    bool benchmark_pod_layer_walk_for_test(
        size_t    num_layers,
        size_t&   out_spans,
        uint32_t& out_legacy_us,
        uint32_t& out_pod_us,
        bool&     out_exact_match
    ) {
        out_spans = 0; out_legacy_us = 0; out_pod_us = 0; out_exact_match = false;
        if (num_layers == 0u || num_layers > 4000u) return false;

        // Build synthetic CSP PWLayer / Mipmap / Level / PWOffscreen nodes matching verified CSP 5.2.1.0 offsets
        struct SynOffscreen { alignas(16) uint8_t bytes[0x120]{}; };
        struct SynMipLevel  { alignas(16) uint8_t bytes[0x80]{}; };
        struct SynMipmap    { alignas(16) uint8_t bytes[0x80]{}; BoostSharedPtr lvl_sp{}; };
        struct SynLayer     { alignas(16) uint8_t bytes[0x260]{}; std::vector<BoostSharedPtr> child_sps; };

        const size_t total_nodes = num_layers + 1u; // node 0 = root folder
        std::vector<SynLayer>     layers(total_nodes);
        std::vector<SynMipmap>    ren_mips(total_nodes), msk_mips(total_nodes);
        std::vector<SynMipLevel>  ren_lvls(total_nodes), msk_lvls(total_nodes);
        std::vector<SynOffscreen> ren_os(total_nodes),   msk_os(total_nodes);

        auto wire_mip = [](SynMipmap& mip, SynMipLevel& lvl, SynOffscreen& os, uintptr_t beg, uintptr_t end, uint32_t tx, uint32_t ty) {
            *reinterpret_cast<uintptr_t*>(os.bytes + 0x100) = beg;
            *reinterpret_cast<uintptr_t*>(os.bytes + 0x108) = end;
            *reinterpret_cast<uint32_t*>(os.bytes + 0x90)   = tx;
            *reinterpret_cast<uint32_t*>(os.bytes + 0x94)   = ty;
            *reinterpret_cast<const uint8_t**>(lvl.bytes + 0x68) = os.bytes;
            mip.lvl_sp.ptr  = lvl.bytes;
            mip.lvl_sp.ctrl = nullptr;
            *reinterpret_cast<const BoostSharedPtr**>(mip.bytes + 0x68) = &mip.lvl_sp;
            *reinterpret_cast<const BoostSharedPtr**>(mip.bytes + 0x70) = &mip.lvl_sp + 1;
        };

        for (size_t i = 1u; i < total_nodes; ++i) {
            uint8_t* lb = layers[i].bytes;
            const uint32_t u0 = static_cast<uint32_t>(i * 2654435761u);
            const uint32_t u1 = static_cast<uint32_t>((i ^ 0xA5A5u) * 2246822519u);
            std::memcpy(lb + g_csp_structs.pwlayer_uuid_lo,      &u0, 4);
            std::memcpy(lb + g_csp_structs.pwlayer_uuid_lo + 4,  &u1, 4);
            std::memcpy(lb + g_csp_structs.pwlayer_uuid_lo + 8,  &u0, 4);
            std::memcpy(lb + g_csp_structs.pwlayer_uuid_lo + 12, &u1, 4);

            const uintptr_t rbeg = 0x20000000ULL + i * 0x10000ULL;
            wire_mip(ren_mips[i], ren_lvls[i], ren_os[i], rbeg, rbeg + 12u * 0x48u, 4u, 3u);
            *reinterpret_cast<const uint8_t**>(lb + 0xB8) = ren_mips[i].bytes;

            if ((i & 3u) == 0u) {
                const uintptr_t mbeg = 0x60000000ULL + i * 0x10000ULL;
                wire_mip(msk_mips[i], msk_lvls[i], msk_os[i], mbeg, mbeg + 12u * 0x48u, 4u, 3u);
                *reinterpret_cast<const uint8_t**>(lb + 0xC8) = msk_mips[i].bytes;
            }
            // Attach into a 4-way tree (depth up to ~6)
            const size_t parent_idx = (i - 1u) / 4u;
            layers[parent_idx].child_sps.push_back(BoostSharedPtr{ layers[i].bytes, nullptr });
        }
        for (size_t i = 0u; i < total_nodes; ++i) {
            if (!layers[i].child_sps.empty()) {
                uint8_t* lb = layers[i].bytes;
                const BoostSharedPtr* b = layers[i].child_sps.data();
                const BoostSharedPtr* e = b + layers[i].child_sps.size();
                *reinterpret_cast<const BoostSharedPtr**>(lb + g_csp_structs.pwlayer_children_beg) = b;
                *reinterpret_cast<const BoostSharedPtr**>(lb + g_csp_structs.pwlayer_children_end) = e;
            }
        }

        LARGE_INTEGER freq{}, t0{}, t1{}, t2{}, t3{};
        QueryPerformanceFrequency(&freq);

        // 1. Legacy recursive std::string walk
        std::vector<OffscreenSpan> leg_spans;
        leg_spans.reserve(128);
        uint64_t leg_hash = 0;
        uint32_t leg_cnt = 0;
        QueryPerformanceCounter(&t0);
        walk_layers_collect(layers[0].bytes, 0, leg_spans, leg_hash, leg_cnt);
        std::sort(leg_spans.begin(), leg_spans.end(), [](const OffscreenSpan& a, const OffscreenSpan& b) {
            return a.beg < b.beg;
        });
        QueryPerformanceCounter(&t1);

        // 2. Warm scratch once, then time zero-alloc single-SEH iterative POD walk via index_layer_tree_from_root
        index_layer_tree_from_root(layers[0].bytes);
        QueryPerformanceCounter(&t2);
        index_layer_tree_from_root(layers[0].bytes);
        QueryPerformanceCounter(&t3);

        auto ax = get_aux();
        bool match = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            const auto& ps = ax->pod_spans;
            out_spans = ps.size();
            match = (last_topo_hash_ == leg_hash) && (last_layer_count_ == leg_cnt) && (ps.size() == leg_spans.size());
            for (size_t i = 0u; match && i < ps.size(); ++i) {
                char hex[33]{};
                uuid16_to_ascii_hex_buf(ps[i].uuid16, hex);
                if (ps[i].beg != leg_spans[i].beg || ps[i].end != leg_spans[i].end ||
                    ps[i].offscreen != leg_spans[i].offscreen || ps[i].is_mask != leg_spans[i].is_mask ||
                    ps[i].tiles_x != leg_spans[i].tiles_x || ps[i].tiles_y != leg_spans[i].tiles_y ||
                    std::memcmp(hex, leg_spans[i].layer_uuid_hex.c_str(), 32u) != 0) {
                    match = false;
                }
            }
        }
        out_exact_match = match;
        out_legacy_us = (freq.QuadPart > 0) ? static_cast<uint32_t>(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart) : 0u;
        out_pod_us    = (freq.QuadPart > 0) ? static_cast<uint32_t>(((t3.QuadPart - t2.QuadPart) * 1000000LL) / freq.QuadPart) : 0u;
        return match;
    }

    static bool extract_clip_metadata_public(
        const std::wstring&               clip_path,
        std::vector<ClipLayerExternalMap>& out_layers,
        std::wstring&                     out_rec_file_path,
        std::wstring&                     out_rec_canvas_name,
        bool&                             out_has_rec_info
    ) {
        ClipMetadata meta{};
        const bool ok = extract_clip_metadata(clip_path, meta);
        out_layers          = std::move(meta.layers);
        out_rec_file_path   = std::move(meta.recovery_file_path);
        out_rec_canvas_name = std::move(meta.recovery_canvas_name);
        out_has_rec_info    = meta.has_recovery_info;
        return ok;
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
    // HOOK 1: PWVOffscreenBlock::LockWrite / TileEntry::UnlockWrite — ~5ns lock-free mark!
    // ------------------------------------------------------------------------
    void on_tile_lock_write(void* tile_entry) noexcept {
        if (!tile_entry || !ready_.load(std::memory_order_relaxed) || !enabled_.load(std::memory_order_relaxed)) return;
        // v3.7.33 + flush-epoch fix: 4-entry TLS dedup ring eliminates >95% of GetTickCount64() + atomic
        // ring-index contention inside brush dabs while NEVER dropping an immediate post-flush tile write!
        struct DedupSlot {
            void*    te      = nullptr;
            uint64_t last_ms = 0;
            uint32_t epoch   = 0;
        };
        thread_local DedupSlot tl_slots[4]{};
        thread_local uint32_t  tl_next = 0;
        thread_local uint32_t  tl_call_seq = 0;
        thread_local uint64_t  tl_cached_ms = 0;

        const uint32_t cur_epoch = global_flush_epoch().load(std::memory_order_acquire);

        // Refresh tick every 32 calls (or on miss) to avoid redundant clock reads inside tight dab loops
        if ((++tl_call_seq & 31u) == 0u || tl_cached_ms == 0) {
            tl_cached_ms = GetTickCount64();
        }
        for (int i = 0; i < 4; ++i) {
            if (tl_slots[i].te == tile_entry) {
                if (tl_slots[i].epoch == cur_epoch && (tl_cached_ms - tl_slots[i].last_ms) < 50ULL) return;
                tl_cached_ms = GetTickCount64();
                if (tl_slots[i].epoch == cur_epoch && (tl_cached_ms - tl_slots[i].last_ms) < 50ULL) return;
                tl_slots[i].last_ms = tl_cached_ms;
                tl_slots[i].epoch   = cur_epoch;
                const uint32_t idx = dirty_write_idx_.fetch_add(1, std::memory_order_relaxed) & (kDirtyRingSize - 1u);
                dirty_ring_[idx].store(tile_entry, std::memory_order_release);
                return;
            }
        }
        tl_cached_ms = GetTickCount64();
        tl_slots[tl_next & 3u] = DedupSlot{ tile_entry, tl_cached_ms, cur_epoch };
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

    // Verified against CSP 5.2.1.0 PWDBSQLiteChunk::Open (0x144263D90 -> 0x14426652E..0x14426653B):
    // mode == 0 opens with flags=6 (SQLITE_OPEN_READWRITE | CREATE = write/save);
    // mode != 0 opens with flags=1 (SQLITE_OPEN_READONLY = read-only open).
    static constexpr bool is_csp_db_chunk_write_mode(int32_t mode) noexcept {
        return mode == 0;
    }

    // ------------------------------------------------------------------------
    // HOOK 3: PWDBSQLiteChunk::Open (0x4263D90) & Close (0x4263940)
    // Tracks active .clip documents, performs zero-copy/hard-link Atomic Ctrl+S Save Guard,
    // and snapshots baseline .clip checkpoints asynchronously!
    // Returns true iff this open is a user .clip write-save (mode == 0, non-internal).
    // ------------------------------------------------------------------------
    bool on_db_chunk_open_pre(void* db_chunk, const void* pw_path, int32_t mode, bool fast_copy = false) {
        if (!db_chunk || !pw_path || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return false;
        wchar_t path_buf[512]{};
        size_t len = 0;
        if (!read_pwstring_pod_seh(reinterpret_cast<const uint8_t*>(pw_path), path_buf, 512, len) || len < 6) return false;
        std::wstring path(path_buf, len);
        if (!ends_with_clip_ci(path)) return false;

        const bool is_internal_backup = is_internal_csp_backup_path(path);
        const bool is_history_own     = is_inside_dir_ci(path, store_.root_dir());
        if (is_history_own) return false;

        const bool is_write_mode = is_csp_db_chunk_write_mode(mode);

        // ATOMIC CTRL+S SAVE GUARD: before CSP overwrites an existing user .clip, ensure the pre-save
        // file is safely preserved without blocking the UI thread on redundant 100+ MB disk copies:
        //   1) If an intact checkpoint for (doc_id, file_size, source_mtime) already exists -> 0 ms skip!
        //   2) Else try same-volume NTFS hard link (<0.2 ms, 0 bytes copied — safe because CSP's
        //      PWTempFile::Commit replaces the target atomically via MoveFileExW without mutating the inode).
        //   3) Fall back to sequential copy only across volumes / non-NTFS filesystems.
        std::wstring guard_path;
        const std::string did = history_util::doc_id_from_path(path);
        if (is_write_mode && !is_internal_backup && atomic_save_.load(std::memory_order_relaxed) &&
            GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const int64_t pre_size  = static_cast<int64_t>(history_util::file_size_bytes(path));
            const int64_t pre_mtime = history_util::file_mtime_epoch_sec(path);
            if (store_.has_matching_checkpoint_try_lock(did, pre_size, pre_mtime)) {
                ClipSaveTurboEngine::s_guard_skipped.fetch_add(1, std::memory_order_relaxed);
            } else {
                guard_path = store_.atomic_guard_dir() + L"\\" + utf8_to_wide(did) + L".pre_save.clip";
                DeleteFileW(guard_path.c_str());
                bool guarded = (CreateHardLinkW(guard_path.c_str(), path.c_str(), nullptr) != 0);
                if (guarded) {
                    ClipSaveTurboEngine::s_guard_hardlinked.fetch_add(1, std::memory_order_relaxed);
                } else {
                    guarded = fast_copy
                        ? (ClipSaveTurboEngine::fast_sequential_copy_file(path.c_str(), guard_path.c_str()) ||
                           CopyFileW(path.c_str(), guard_path.c_str(), FALSE) != 0)
                        : (CopyFileW(path.c_str(), guard_path.c_str(), FALSE) != 0);
                }
                if (guarded) {
                    if (stats_) stats_->history_atomic_guards.fetch_add(1, std::memory_order_relaxed);
                } else {
                    guard_path.clear();
                }
            }
        }

        auto ax = get_aux();
        std::lock_guard<std::mutex> lk(state_mtx_);
        OpenChunkInfo info{};
        info.path               = path;
        info.doc_id             = did;
        info.is_write           = is_write_mode;
        info.is_internal_backup = is_internal_backup;
        info.atomic_guard_path  = guard_path;
        info.open_tick_ms       = is_write_mode ? GetTickCount64() : 0ULL;
        open_chunks_[db_chunk]  = std::move(info);

        if (!is_internal_backup) {
            set_active_document_locked(ax.get(), did, path);
            ax->doc_opened_seq[did] = ++ax->next_opened_seq;
        }
        return is_write_mode && !is_internal_backup;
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
            // Only a first guess for Clip Studio's own backups: the layers in the backup decide later, in the background.
            cur_doc_id   = active_doc_.id();
            cur_doc_path = active_doc_.path();
        }

        if (info.is_write && !info.is_internal_backup && info.open_tick_ms > 0ULL) {
            const uint64_t now_ms = GetTickCount64();
            const uint64_t dt_ms  = (now_ms >= info.open_tick_ms) ? (now_ms - info.open_tick_ms) : 0ULL;
            ClipSaveTurboEngine::s_save_open_count.fetch_add(1, std::memory_order_relaxed);
            ClipSaveTurboEngine::s_save_last_ms.store(dt_ms, std::memory_order_relaxed);
            ClipSaveTurboEngine::s_save_total_ms.fetch_add(dt_ms, std::memory_order_relaxed);
        }

        // Defer cleanup of atomic pre-save guard until background verify_clip_file confirms target integrity!
        const bool enabled_now = enabled_.load(std::memory_order_relaxed);
        const bool path_exists = (GetFileAttributesW(info.path.c_str()) != INVALID_FILE_ATTRIBUTES);

        if (!enabled_now || !path_exists) {
            if (!info.atomic_guard_path.empty()) {
                BgTask vtask{};
                vtask.kind              = BgTask::Kind::VerifyAtomicGuard;
                vtask.doc_id            = info.doc_id;
                vtask.original_path     = info.path;
                vtask.source_clip       = info.path;
                vtask.atomic_guard_path = std::move(info.atomic_guard_path);
                enqueue_bg_task(std::move(vtask));
            }
            return;
        }

        // Enqueue background baseline checkpoint + ExternalID extraction + deferred atomic guard verify!
        // Note: do NOT drop internal RecoveryBackup files when cur_doc_id is empty — unsaved
        // documents carry their own CanvasName in RecoveryInfo and get their own history timeline!
        if (auto ax = get_aux()) {
            ax->last_enqueued_cp_edit_tick.store(last_edit_tick_.load(std::memory_order_relaxed), std::memory_order_release);
        }
        // The remembered match can still be the first file of a Save As. From here on, edits are queued behind the new
        // file's checkpoint, so they can go to its history. Not earlier: before this they would end up on its old one.
        if (!info.is_internal_backup) {
            if (auto ax = get_aux()) ax->doc_map_epoch.fetch_add(1, std::memory_order_release);
        }
        BgTask task{};
        task.kind              = BgTask::Kind::SnapshotCheckpoint;
        task.atomic_guard_path = std::move(info.atomic_guard_path);
        if (info.is_internal_backup) {
            task.doc_id        = cur_doc_id;
            task.original_path = cur_doc_path;
            task.source_clip   = info.path;
            task.reason        = "idle_structural";
        } else {
            task.doc_id        = info.doc_id;
            task.original_path = info.path;
            task.source_clip   = info.path;
            task.reason        = info.is_write ? "save" : "open";
        }
        enqueue_bg_task(std::move(task));
    }

    // ------------------------------------------------------------------------
    // HOOK 4: PWUndoModel::NotifySingle (0x1BEDA50) & NotifyBatch (0x1BEDC40)
    // Fires right after every stroke, fill, transform, undo, redo, or group edit!
    // ------------------------------------------------------------------------
    void on_undo_commit(void* undo_model, int32_t op_type, DWORD ui_tid, bool is_structural_hint = false) {
        if (!undo_model || !is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        if (op_type == 0) return; // stack clear

        auto ax = get_aux();
        ax->diag_undo_in.fetch_add(1, std::memory_order_relaxed);

        // Verify this PWUndoModel IS a PWCanvasModel (inherits at +0x00)
        uint64_t vt = 0;
        if (!read_u64_seh(undo_model, vt) || vt != canvas_model_vtable_) {
            ax->diag_vt_miss.fetch_add(1, std::memory_order_relaxed);
            ax->diag_last_vt_seen.store(vt, std::memory_order_relaxed);
            return;
        }

        ensure_ui_ready_and_check_crash(ui_tid);
        const uint64_t now_ms = GetTickCount64();
        last_edit_tick_.store(now_ms, std::memory_order_relaxed);
        pending_op_kind_.store(op_type, std::memory_order_relaxed);
        if (is_structural_hint) {
            force_reindex_.store(true, std::memory_order_relaxed);
            structural_dirty_.store(true, std::memory_order_relaxed);
        }
        ax->last_canvas_model.store(undo_model, std::memory_order_release);
        ax->unbacked_edit_pending.store(true, std::memory_order_release);

        // Arm both pen-lift debounce timer AND idle-backup timer on the UI thread!
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && IsWindow(mh)) {
            if (ui_tid == 0 || GetCurrentThreadId() == ui_tid) {
                arm_timers_on_ui_thread(mh, false);
            } else {
                PostMessageW(mh, kMsgArmTimers, 0, 0);
            }
        }
    }

    // ------------------------------------------------------------------------
    // HOOK 5: URAutoRecoverySaver::OnTimer (0x620F40)
    // ALWAYS suppresses CSP's UI-blocking synchronous AutoRecovery save (wait cursor +
    // multi-second freeze + input block) whenever replace_autorec_ is enabled!
    // CSP-Turbo's 1-second post-pen-lift micro-budgeted WAL snapshots + off-thread
    // background compaction cover backups 100% invisibly with zero interruption.
    // ------------------------------------------------------------------------
    bool should_suppress_stock_autorecovery() noexcept {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return false;
        if (!replace_autorec_.load(std::memory_order_relaxed)) return false;

        auto ax = try_get_aux();
        const uint32_t idle_sec = checkpoint_idle_sec_.load(std::memory_order_relaxed);
        const uint64_t now      = GetTickCount64();

        // Keep our invisible background compaction timer armed when edits are pending
        if (idle_sec > 0 && ax && ax->unbacked_edit_pending.load(std::memory_order_relaxed)) {
            uint64_t prev_arm = ax->last_suppressed_rearm_ms.load(std::memory_order_relaxed);
            if (now - prev_arm >= 5000ULL &&
                ax->last_suppressed_rearm_ms.compare_exchange_strong(prev_arm, now, std::memory_order_relaxed)) {
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) {
                    PostMessageW(mh, kMsgArmTimers, 1, 0);
                }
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
        auto ax = get_aux();
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            front_document_locked(ax.get(), doc_id, doc_path);
        }
        // The path is normally known already. If not, the store may have it, but this is the UI thread: never wait for it.
        if (!doc_id.empty() && doc_path.empty() && store_.try_document_path(doc_id, doc_path)) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            remember_doc_path_locked(ax.get(), doc_id, doc_path);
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

    void index_layer_tree_from_root_for_test(const uint8_t* root) {
        index_layer_tree_from_root(root);
    }

    void verify_and_release_atomic_guard_for_test(const std::wstring& source_clip, const std::wstring& guard_path) noexcept {
        verify_and_release_atomic_guard(source_clip, guard_path);
    }

    static LRESULT CALLBACK msg_wnd_proc_for_test(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return msg_wnd_proc(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

private:
    struct OpenChunkInfo {
        std::wstring path;
        std::string  doc_id;
        bool         is_write           = false;
        bool         is_internal_backup = false;
        std::wstring atomic_guard_path;
        uint64_t     open_tick_ms       = 0ULL;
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
        enum class Kind : uint8_t { SnapshotCheckpoint, WriteTileCommit, Prune, LoadLayerMap, CompactCheckpoint, AttachCommitPreview, VerifyAtomicGuard, RepairIdentities };
        Kind                          kind = Kind::WriteTileCommit;
        std::string                   doc_id;
        std::wstring                  original_path;
        std::wstring                  source_clip;
        std::wstring                  atomic_guard_path;
        std::string                   reason;
        int64_t                       checkpoint_id = 0;
        int32_t                       op_kind       = 2;
        bool                          is_structural = false;
        std::vector<JournalTileInput> tiles;
    };

    // Out-of-line runtime state keyed by `const RunningFileHistoryEngine*` so
    // `sizeof(RunningFileHistoryEngine)` and all Gen-0 member offsets stay 100% ABI-identical!
    using GetActiveCanvasFn = BoostSharedPtr*(__fastcall*)(void* ur_app, BoostSharedPtr* out_sp);
    using SharedPtrDtorFn   = void(__fastcall*)(BoostSharedPtr* sp);
    using EvtIdRegFn        = void*(__fastcall*)(void* out_obj, const char* guid, const char* name, int32_t flag);
    using EvtIdGetFn        = uint32_t(__fastcall*)(const void* obj);
    using CmdDispatchFn     = void(__fastcall*)(uint32_t evt_id);
    using CmdGuardFn        = int32_t(__fastcall*)();
    using LayerHasPropFn    = uint8_t(__fastcall*)(const void* layer, uint32_t prop_id);
    using LayerIsEffVisFn   = uint8_t(__fastcall*)(const void* layer);
    using GetPropColorFn    = int32_t(__fastcall*)(void* layer, int32_t prop_id, uint32_t* out_rgb3);
    using IsPassthroughFn   = int32_t(__fastcall*)(void* layer);

    struct MipChainWeakSlot {
        void*    px            = nullptr;
        void*    ctrl          = nullptr;
        int32_t  mip_lvl       = 0;
        uint64_t paint_gen     = 0;
        uint64_t paint_tick_ms = 0;
        int64_t  view_area     = 0;
    };

    struct RootMipRefs {
        MipChainWeakSlot main_mip{};
        MipChainWeakSlot nav_mip{};
        void*            lm_px   = nullptr;
        void*            lm_ctrl = nullptr;
    };

    struct LivePreviewCanvas {
        int32_t               w             = 0;
        int32_t               h             = 0;
        int32_t               canvas_w      = 0;
        int32_t               canvas_h      = 0;
        bool                  seeded_base   = false;
        bool                  has_live_sync = false;
        uint64_t              base_epoch    = 0;
        std::vector<uint8_t>  bgra;         // straight 32bpp BGRA (w * h * 4)
        std::vector<uint64_t> tile_sigs;    // per-tile (offscreen, write_gen, blk) signature
    };

    struct PendingPreviewFrame {
        int32_t              w          = 0;
        int32_t              h          = 0;
        int32_t              canvas_w   = 0;
        int32_t              canvas_h   = 0;
        uint64_t             base_epoch = 0;
        std::vector<uint8_t> bgra;    // straight 32bpp BGRA -> PNG encoded strictly on BG thread!
    };

    struct AuxState {
        TileEntryLockReadFn   fn_te_lock_read   = nullptr;
        TileEntryUnlockReadFn fn_te_unlock_read = nullptr;
        GetActiveCanvasFn     fn_get_active_cm  = nullptr;
        SharedPtrDtorFn       fn_sp_dtor        = nullptr;
        void**                app_ctx_slot      = nullptr;
        EvtIdRegFn            fn_evtid_reg      = nullptr;
        EvtIdGetFn            fn_evtid_get      = nullptr;
        CmdDispatchFn         fn_cmd_dispatch   = nullptr;
        CmdGuardFn            fn_guard_popup    = nullptr;
        CmdGuardFn            fn_guard_glock    = nullptr;
        GetMipLevelFn         fn_get_mip_lvl    = nullptr;
        AccCtorFn             fn_acc_ctor       = nullptr;
        AccDtorFn             fn_acc_dtor       = nullptr;
        AccLockRectFn         fn_acc_lock_rect  = nullptr;
        AccSeekFn             fn_acc_seek       = nullptr;
        AccPtrFn              fn_acc_rgb_ptr    = nullptr;
        AccPtrFn              fn_acc_alpha_ptr  = nullptr;
        AccIntFn              fn_acc_rgb_str    = nullptr;
        AccIntFn              fn_acc_alpha_str  = nullptr;
        AccIntFn              fn_acc_rgb_bpp    = nullptr;
        AccIntFn              fn_acc_alpha_bpp  = nullptr;
        PWOffCreateFn         fn_off_create     = nullptr;
        PWOffInitRgbaFn       fn_off_init_rgba  = nullptr;
        Void1Fn               fn_layer_ren_ctor = nullptr;
        Void1Fn               fn_layer_ren_dtor = nullptr;
        Void1Fn               fn_blk_ren_ctor   = nullptr;
        Void1Fn               fn_blk_ren_dtor   = nullptr;
        LayerHasPropFn        fn_layer_has_prop = nullptr;
        LayerIsEffVisFn       fn_layer_eff_vis  = nullptr;
        GetPropColorFn        fn_get_prop_color = nullptr;
        IsPassthroughFn       fn_is_passthrough = nullptr;
        HistoryPreviewHostCallbacks preview_host_cbs{};
        BoostSharedPtr        tier2_off_sp{ nullptr, nullptr };
        int32_t               tier2_off_w             = 0;
        int32_t               tier2_off_h             = 0;
        uint64_t              tier2_cooldown_until_ms = 0;
        uint32_t              evt_save_rec_imm  = 0;
        uint32_t              evt_pad_          = 0;
        uint64_t              evt_save_rec_buf[5]{};

        std::atomic<uint32_t>       pending_cp_tasks{0};
        std::atomic<uint32_t>       defer_retry_count{0};
        std::atomic<bool>           bg_executing{false};
        bool                        bg_interrupted = false; // worker only: the running task gave way to a stop, not done
        bool                        bg_must_finish = false; // worker only: the running task may not give way
        std::mutex                  worker_mtx;             // guards starting and stopping the worker
        std::atomic<bool>           worker_restart_due{false};
        std::atomic<bool>           shutting_down{false};   // no next worker: nothing will build on a late checkpoint
        // Tree and preview payloads stay with the version of the DLL that queued them. Numbers that never repeat across
        // versions let a worker tell its own from those of the next one.
        const uint64_t              token_base = (GetTickCount64() << 20) | 1ULL;
        std::atomic<void*>          last_canvas_model{nullptr};
        std::atomic<const uint8_t*> last_indexed_root{nullptr};
        std::atomic<bool>           unbacked_edit_pending{false};
        std::atomic<uint64_t>       last_enqueued_cp_edit_tick{0};
        std::atomic<uint64_t>       last_idle_trigger_edit_tick{0};
        std::atomic<uint64_t>       last_idle_trigger_ms{0};
        std::atomic<uint64_t>       last_suppressed_rearm_ms{0};
        std::atomic<uint64_t>       last_cp_completed_ms{0};
        std::atomic<uint32_t>       commits_since_cp{0};
        std::atomic<uint64_t>       store_mutation_seq{0};
        std::atomic<bool>           idle_dispatching{false};

        // Twin open/save checkpoint dedup (guarded by state_mtx_)
        std::string  last_cp_doc_id;
        int64_t      last_cp_file_size = 0;
        int64_t      last_cp_src_mtime = 0;
        uint64_t     last_cp_tick_ms   = 0;
        std::string  last_cp_reason;

        // Headless test hooks (unused in live CSP)
        std::atomic<bool>    test_mode{false};
        std::atomic<bool>    test_sim_pen_down{false};
        HistoryIdleTriggerFn test_idle_cb  = nullptr;
        void*                test_idle_ctx = nullptr;

        // Live pipeline diagnostic counters (zero ABI impact — out-of-line AuxState)
        std::atomic<uint32_t> diag_undo_in{0};
        std::atomic<uint32_t> diag_vt_miss{0};
        std::atomic<uint32_t> diag_flush_in{0};
        std::atomic<uint32_t> diag_flush_nodoc{0};
        std::atomic<uint32_t> diag_flush_empty{0};
        std::atomic<uint32_t> diag_flush_nomap{0};
        std::atomic<uint32_t> diag_flush_live_tiles{0};
        std::atomic<uint32_t> diag_flush_miss_te{0};
        std::atomic<uint32_t> diag_flush_enq{0};
        std::atomic<uint32_t> diag_tile_copy_fail{0};
        std::atomic<uint32_t> diag_idle_fire{0};
        std::atomic<uint32_t> diag_idle_busy{0};
        std::atomic<uint32_t> diag_idle_noneed{0};
        std::atomic<uint32_t> diag_idle_disp{0};
        std::atomic<uint64_t> diag_last_vt_seen{0};
        std::atomic<uint32_t> diag_last_flush_us{0};
        std::atomic<uint32_t> diag_max_flush_us{0};
        std::atomic<uint32_t> diag_yields{0};
        std::atomic<uint32_t> diag_bg_compacts{0};
        std::atomic<uint32_t> diag_prev_ok{0};
        std::atomic<uint32_t> diag_prev_tiles{0};
        std::atomic<uint32_t> diag_prev_last_us{0};
        std::atomic<uint32_t> diag_prev_fail{0};
        std::atomic<uint32_t> diag_prev_fail_mask{0};
        std::atomic<uint32_t> diag_prev_tier1_ok{0};
        std::atomic<uint32_t> diag_prev_tier2_ok{0};
        std::atomic<uint32_t> diag_prev_partial_reject{0};
        std::atomic<uint32_t> diag_tree_commits{0};
        std::atomic<uint32_t> diag_cow_seeded{0};
        std::atomic<uint32_t> diag_folder_spans_skipped{0};
        std::atomic<uint32_t> diag_compact_rebased{0};
        std::atomic<uint32_t> diag_tree_capture_us_max{0};
        std::atomic<uint64_t> last_miss_reindex_ms{0};
        std::atomic<uint64_t> last_index_ms{0};
        std::atomic<int64_t>  last_commit_id{0};
        std::unordered_map<std::string, int64_t> last_commit_id_by_doc; // guarded by state_mtx_
        std::atomic<uint64_t> next_base_preview_epoch{1};

        // UI-thread-only leftover dirty tiles when a large stroke/fill exceeds our 2ms micro-budget
        // or yields immediately to a fresh pen-down!
        std::vector<uintptr_t> pending_dirty_tes;

        // UI-thread-only one-time tracker for seeding existing non-empty tiles of newly created
        // unmapped layers so artwork drawn before the first WAL flush is also 100% backed up!
        std::unordered_set<std::string> seeded_live_layers;

        // Cached O(1) doc-match state (guarded by state_mtx_) — eliminates 2,000-layer deep-copy on UI flush!
        std::atomic<uint64_t> doc_map_epoch{1};
        uint64_t              cached_match_epoch = 0;
        uint64_t              last_cow_checked_epoch = 0;
        std::string           cached_match_doc_id;
        int64_t               cached_match_cp_id = 0;

        // Zero-alloc flat POD layer offscreen spans & tree nodes (out-of-line in AuxState -> 100% Gen-0 ABI-safe!)
        struct PodOffscreenSpan {
            uintptr_t   beg       = 0;
            uintptr_t   end       = 0;
            const void* offscreen = nullptr;
            uint8_t     uuid16[16]{};
            uint32_t    tiles_x   = 0;
            uint32_t    tiles_y   = 0;
            uint32_t    off_w     = 0;
            uint32_t    off_h     = 0;
            int32_t     off_ox    = 0;
            int32_t     off_oy    = 0;
            bool        is_mask   = false;
            uint8_t     pad_[7]{};
        };
        struct WalkFramePod {
            const uint8_t* node           = nullptr;
            int32_t        depth          = 0;
            int32_t        parent_pod_idx = -1;
        };
        struct RawLayerTreeNodePod {
            uint8_t  uuid16[16]{};
            int32_t  parent_idx        = -1;
            uint8_t  kind              = 0;
            uint8_t  flags             = 0;
            uint8_t  is_selected       = 0;
            uint8_t  pad0_             = 0;
            uint16_t name_len          = 0;
            uint16_t pad1_             = 0;
            uint32_t name_off          = 0u;
            uint32_t layer_type        = 1u;
            uint32_t layer_folder      = 0u;
            uint32_t layer_visibility  = 1u;
            uint32_t layer_lock        = 0u;
            uint32_t layer_clip        = 0u;
            uint32_t layer_masking     = 0u;
            int32_t  opacity           = 256;
            int32_t  blend_mode        = 0;
            int32_t  offset_x          = 0;
            int32_t  offset_y          = 0;
            int32_t  render_off_x      = 0;
            int32_t  render_off_y      = 0;
            int32_t  mask_off_x        = 0;
            int32_t  mask_off_y        = 0;
            int32_t  mask_offscr_x     = 0;
            int32_t  mask_offscr_y     = 0;
            uint32_t use_palette_color = 0u;
            uint32_t pal_r             = 0u;
            uint32_t pal_g             = 0u;
            uint32_t pal_b             = 0u;
            uint32_t draw_color_enable = 0u;
            uint32_t draw_main_r       = 0u;
            uint32_t draw_main_g       = 0u;
            uint32_t draw_main_b       = 0u;
            uint32_t draw_sub_r        = 0u;
            uint32_t draw_sub_g        = 0u;
            uint32_t draw_sub_b        = 0u;
            int32_t  expr_index        = 0;
            int32_t  expr_black        = 1;
            int32_t  expr_white        = 1;
            uint32_t r_w               = 0u;
            uint32_t r_h               = 0u;
            uint32_t r_tx              = 0u;
            uint32_t r_ty              = 0u;
            uint32_t r_raw_len         = 0u;
            uint32_t r_tw              = 256u;
            uint32_t r_th              = 256u;
            uint32_t r_is_1bit_mono    = 0u;
            uint32_t m_w               = 0u;
            uint32_t m_h               = 0u;
            uint32_t m_tx              = 0u;
            uint32_t m_ty              = 0u;
            uint32_t m_raw_len         = 0u;
            uint32_t m_tw              = 256u;
            uint32_t m_th              = 256u;
        };
        static_assert(sizeof(RawLayerTreeNodePod) == 212u, "RawLayerTreeNodePod must have zero uninitialized padding");
        struct LayerBaseGrid {
            uint32_t r_tx       = 0u;
            uint32_t r_ty       = 0u;
            int32_t  r_ox       = 0;
            int32_t  r_oy       = 0;
            uint32_t m_tx       = 0u;
            uint32_t m_ty       = 0u;
            int32_t  m_ox       = 0;
            int32_t  m_oy       = 0;
            bool     has_render = false;
            bool     has_mask   = false;
        };
        std::vector<PodOffscreenSpan>       pod_spans;          // guarded by state_mtx_
        std::vector<PodOffscreenSpan>       scratch_pod_spans;  // UI-thread reusable scratch (allocated once, never shrunk)
        std::vector<WalkFramePod>           scratch_walk_stack; // UI-thread reusable DFS stack (0 mallocs per reindex)
        std::vector<RawLayerTreeNodePod>    scratch_tree_pods;  // UI-thread reusable tree capture scratch (allocated once, never shrunk)
        std::vector<wchar_t>                scratch_name_arena; // UI-thread reusable UTF-16 name arena for compact RawLayerTreeNodePod
        std::unique_ptr<uint8_t[]>          scratch_tree_raw;   // UI-thread reusable uninitialized CTLT v1 buffer (0 memset/push_back)
        size_t                              scratch_tree_raw_cap = 0u;
        std::vector<uint8_t>                latest_tree_blob;   // guarded by state_mtx_
        std::array<uint8_t, 16>             latest_tree_hash{}; // guarded by state_mtx_
        std::array<uint8_t, 16>             latest_pod_hash{};  // guarded by state_mtx_ (fast-skip CTLT re-serialization when POD tree unchanged)
        bool                                has_latest_tree = false; // guarded by state_mtx_
        bool                                has_latest_pod_hash = false; // guarded by state_mtx_
        struct PendingTreePayload {
            std::vector<uint8_t>    blob;
            std::array<uint8_t, 16> hash{};
        };
        uint64_t next_tree_tok = token_base; // guarded by state_mtx_
        std::unordered_map<uint64_t, PendingTreePayload> pending_trees_by_tok; // per-task tree payload (keeps Gen-0 BgTask ABI & exact commit order!)
        std::unordered_map<std::string, std::array<uint8_t, 16>> last_queued_tree_hash_by_doc; // guarded by state_mtx_
        std::unordered_map<std::string, std::array<uint8_t, 16>> last_committed_tree_hash_by_doc; // guarded by state_mtx_
        std::unordered_map<std::string, std::unordered_map<std::string, LayerBaseGrid>> doc_layer_base_grid; // guarded by state_mtx_
        uint32_t                            last_walk_folder_skips = 0u;
        std::unordered_map<std::string, std::wstring> doc_paths;      // guarded by state_mtx_: history id -> its own file
        std::unordered_map<std::string, uint64_t>     doc_opened_seq; // guarded by state_mtx_: order of the last open or save
        uint64_t                                      next_opened_seq = 0ULL; // guarded by state_mtx_

        // Deferred preview-only micro-slice when a large tile flush hits the 2 ms budget or pen-down (UI-thread only)
        struct DeferredPreviewPending {
            bool                 active        = false;
            uint8_t              retries       = 0;
            uint8_t              defer_waits   = 0;
            std::string          doc_id;
            int64_t              checkpoint_id = 0;
            const uint8_t*       root_layer    = nullptr;
            std::vector<int32_t> dirty_boxes_flat;
        };
        DeferredPreviewPending deferred_preview;
        uint32_t               last_prev_defer_ms = 0u; // non-zero when Tier 2 was transiently deferred (cooldown / active stroke)

        // Live composited canvas preview tracking (100% out-of-line -> zero Gen-0 ABI change!)
        std::mutex                                         mip_mtx;
        std::unordered_map<const uint8_t*, RootMipRefs>    mip_refs;
        std::mutex                                         prev_mtx;
        std::unordered_map<std::string, PendingPreviewFrame> doc_base_previews; // pre-decoded on BG thread
        std::unordered_map<std::string, LivePreviewCanvas>   live_previews;     // UI-thread running thumbnail
        std::atomic<uint64_t>                              next_prev_token{token_base};
        std::unordered_map<uint64_t, PendingPreviewFrame>  pending_previews;    // UI -> BG PNG encode handoff

        // Lock-free emergency crash sidecar POD state (0 mutex, 0 heap in crash handler)
        static constexpr size_t kMaxEmergencySpans = 256u;
        wchar_t                 emergency_dir_pod[MAX_PATH]{};
        char                    active_doc_id_pod[64]{};
        std::atomic<int64_t>    active_cp_id_pod{0};
        PodOffscreenSpan        emergency_spans[2][kMaxEmergencySpans]{};
        std::atomic<uint32_t>   emergency_span_count[2]{};
        std::atomic<uint32_t>   emergency_span_active{0u};
        std::atomic<uint32_t>   emergency_flushed{0u};
        uint32_t                emergency_pid_override_pod = 0u;
    };

    inline static std::atomic<AuxState*> s_emergency_active_aux_{nullptr};

    static void publish_emergency_doc_pod(AuxState* ax, const std::string& doc_id, int64_t cp_id) noexcept {
        if (!ax || doc_id.empty()) return;
        const size_t n = std::min<size_t>(doc_id.size(), sizeof(ax->active_doc_id_pod) - 1u);
        std::memcpy(ax->active_doc_id_pod, doc_id.data(), n);
        ax->active_doc_id_pod[n] = '\0';
        ax->active_cp_id_pod.store(cp_id, std::memory_order_release);
    }

    // Nobody is known to own the strokes on screen. Better no rescue file than one in another drawing's history.
    static void withdraw_emergency_doc_pod(AuxState* ax) noexcept {
        if (!ax) return;
        ax->active_doc_id_pod[0] = '\0';
        ax->active_cp_id_pod.store(0, std::memory_order_release);
    }

    static void publish_emergency_spans_locked(AuxState* ax) noexcept {
        if (!ax) return;
        const uint32_t cur  = ax->emergency_span_active.load(std::memory_order_relaxed) & 1u;
        const uint32_t next = 1u - cur;
        const uint32_t cnt  = static_cast<uint32_t>(std::min<size_t>(ax->pod_spans.size(), AuxState::kMaxEmergencySpans));
        if (cnt > 0u) {
            std::memcpy(ax->emergency_spans[next], ax->pod_spans.data(), cnt * sizeof(AuxState::PodOffscreenSpan));
        }
        ax->emergency_span_count[next].store(cnt, std::memory_order_release);
        ax->emergency_span_active.store(next, std::memory_order_release);
    }

    template <typename MetaVec>
    static void populate_base_grid_locked(AuxState* ax, const std::string& doc_id, const MetaVec& layers) {
        if (!ax || doc_id.empty()) return;
        std::unordered_map<std::string, AuxState::LayerBaseGrid> grid;
        grid.reserve(layers.size());
        for (const auto& r : layers) {
            AuxState::LayerBaseGrid g{};
            if (r.render_ext_id.size() == 40u) {
                g.has_render = true;
                g.r_tx = r.render_tx;
                g.r_ty = r.render_ty;
                g.r_ox = r.render_off_ox;
                g.r_oy = r.render_off_oy;
            }
            if (r.mask_ext_id.size() == 40u) {
                g.has_mask = true;
                g.m_tx = r.mask_tx;
                g.m_ty = r.mask_ty;
                g.m_ox = r.mask_off_ox;
                g.m_oy = r.mask_off_oy;
            }
            if (g.has_render || g.has_mask) {
                grid[r.layer_uuid_hex] = g;
            }
        }
        ax->doc_layer_base_grid[doc_id] = std::move(grid);
    }

    static std::atomic<uint32_t>& global_flush_epoch() noexcept {
        static std::atomic<uint32_t> s_epoch{1};
        return s_epoch;
    }

    static std::mutex& aux_map_mutex() noexcept {
        static std::mutex s_mtx;
        return s_mtx;
    }

    static std::unordered_map<const RunningFileHistoryEngine*, std::shared_ptr<AuxState>>& aux_map() {
        static std::unordered_map<const RunningFileHistoryEngine*, std::shared_ptr<AuxState>> s_map;
        return s_map;
    }

    std::shared_ptr<AuxState> get_aux() const {
        std::lock_guard<std::mutex> lk(aux_map_mutex());
        auto& m = aux_map();
        auto& sp = m[this];
        if (!sp) sp = std::make_shared<AuxState>();
        return sp;
    }

    std::shared_ptr<AuxState> try_get_aux() const noexcept {
        try {
            std::lock_guard<std::mutex> lk(aux_map_mutex());
            auto& m = aux_map();
            auto it = m.find(this);
            return (it != m.end()) ? it->second : std::shared_ptr<AuxState>{};
        } catch (...) {
            return {};
        }
    }

    void erase_aux() const noexcept {
        try {
            std::lock_guard<std::mutex> lk(aux_map_mutex());
            aux_map().erase(this);
        } catch (...) {}
    }

    static uint32_t register_save_recovery_imm_evt_seh(AuxState* ax) noexcept {
        if (!ax || !ax->fn_evtid_reg || !ax->fn_evtid_get) return 0u;
        __try {
            // Verified against CLIPStudioPaint.exe @ 0x14001C170:
            //   EvtId::Register(0x145E01248, "742DEA58-ED6B-4402-BC11-20DFC6D08040", "filesaveasrecoveryimmediately", 1)
            static constexpr char kCmdGuid[] = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
            ax->fn_evtid_reg(ax->evt_save_rec_buf, kCmdGuid, "filesaveasrecoveryimmediately", 1);
            return ax->fn_evtid_get(ax->evt_save_rec_buf);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0u;
        }
    }

    void bind_runtime_symbols(uint8_t* exe_base) noexcept {
        exe_base_            = exe_base;
        const uint64_t cm_vt = g_sym_table.vtable_rva("PWCanvasModel");
        if (exe_base && cm_vt) {
            canvas_model_vtable_ = reinterpret_cast<uint64_t>(exe_base + cm_vt);
        }
        fn_tile_lock_   = g_sym_table.helper_fn<TileHandleLockFn>("TileHandle::Lock");
        fn_tile_unlock_ = g_sym_table.helper_fn<TileHandleUnlockFn>("TileHandle::Unlock");

        if (auto ax = get_aux()) {
            ax->fn_te_lock_read   = g_sym_table.helper_fn<TileEntryLockReadFn>("TileEntry::LockRead");
            ax->fn_te_unlock_read = g_sym_table.helper_fn<TileEntryUnlockReadFn>("TileEntry::UnlockRead");
            ax->fn_get_active_cm  = g_sym_table.helper_fn<GetActiveCanvasFn>("URApp::GetActiveCanvasModel");
            ax->fn_sp_dtor        = g_sym_table.helper_fn<SharedPtrDtorFn>("SharedPtr::Dtor");
            ax->app_ctx_slot      = g_sym_table.global_ptr<void*>("PWAppContextPtr");
            ax->fn_evtid_reg      = g_sym_table.helper_fn<EvtIdRegFn>("EvtId::Register");
            ax->fn_evtid_get      = g_sym_table.helper_fn<EvtIdGetFn>("EvtId::Get");
            ax->fn_cmd_dispatch   = g_sym_table.helper_fn<CmdDispatchFn>("Cmd::Dispatch");
            ax->fn_guard_popup    = g_sym_table.helper_fn<CmdGuardFn>("Cmd::GuardPopupCapture");
            ax->fn_guard_glock    = g_sym_table.helper_fn<CmdGuardFn>("Cmd::GuardGlobalLock");
            ax->fn_get_mip_lvl    = g_sym_table.helper_fn<GetMipLevelFn>("CanvasMipChain::GetLevel");
            ax->fn_acc_ctor       = g_sym_table.helper_fn<AccCtorFn>("TileAcc::Ctor");
            ax->fn_acc_dtor       = g_sym_table.helper_fn<AccDtorFn>("TileAcc::Dtor");
            ax->fn_acc_lock_rect  = g_sym_table.helper_fn<AccLockRectFn>("TileAcc::LockRect");
            ax->fn_acc_seek       = g_sym_table.helper_fn<AccSeekFn>("TileAcc::Seek");
            ax->fn_acc_rgb_ptr    = g_sym_table.helper_fn<AccPtrFn>("TileAcc::GetRgbPtr");
            ax->fn_acc_alpha_ptr  = g_sym_table.helper_fn<AccPtrFn>("TileAcc::GetAlphaPtr");
            ax->fn_acc_rgb_str    = g_sym_table.helper_fn<AccIntFn>("TileAcc::GetRgbStride");
            ax->fn_acc_alpha_str  = g_sym_table.helper_fn<AccIntFn>("TileAcc::GetAlphaStride");
            ax->fn_acc_rgb_bpp    = g_sym_table.helper_fn<AccIntFn>("TileAcc::GetRgbBpp");
            ax->fn_acc_alpha_bpp  = g_sym_table.helper_fn<AccIntFn>("TileAcc::GetAlphaBpp");
            ax->fn_off_create     = g_sym_table.helper_fn<PWOffCreateFn>("PWOffscreen::Create");
            ax->fn_off_init_rgba  = g_sym_table.helper_fn<PWOffInitRgbaFn>("PWOffscreen::InitRgba");
            ax->fn_layer_ren_ctor = g_sym_table.helper_fn<Void1Fn>("PWLayerRenderer::Ctor");
            ax->fn_layer_ren_dtor = g_sym_table.helper_fn<Void1Fn>("PWLayerRenderer::Dtor");
            ax->fn_blk_ren_ctor   = g_sym_table.helper_fn<Void1Fn>("PWBlockRender::Ctor");
            ax->fn_blk_ren_dtor   = g_sym_table.helper_fn<Void1Fn>("PWBlockRender::Dtor");
            ax->fn_layer_has_prop = g_sym_table.helper_fn<LayerHasPropFn>("PWLayer::HasProp");
            ax->fn_layer_eff_vis  = g_sym_table.helper_fn<LayerIsEffVisFn>("PWLayer::IsEffectiveVisible");
            ax->fn_get_prop_color = g_sym_table.helper_fn<GetPropColorFn>("PropBag::GetColor");
            ax->fn_is_passthrough = g_sym_table.helper_fn<IsPassthroughFn>("PWLayer::IsPassthrough");
            ax->evt_save_rec_imm  = register_save_recovery_imm_evt_seh(ax.get());
        }
    }

    // Exact Boost/MSVC sp_counted_base weak/strong ref helpers (verified on CSP 5.2.1.0 @ 0x142506FF2..0x142507073)
    static bool acquire_weak_ctrl_seh(void* ctrl) noexcept {
        if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return false;
        __try {
            auto* wcnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(ctrl) + 0x0C);
            InterlockedIncrement(wcnt);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void release_weak_ctrl_seh(void* ctrl) noexcept {
        if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return;
        __try {
            auto* wcnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(ctrl) + 0x0C);
            if (InterlockedExchangeAdd(wcnt, -1) == 1) {
                void** vtbl = *reinterpret_cast<void***>(ctrl);
                using DestroyFn = void(__fastcall*)(void*);
                if (vtbl && vtbl[2]) reinterpret_cast<DestroyFn>(vtbl[2])(ctrl);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static bool try_lock_weak_to_strong_seh(void* ctrl) noexcept {
        if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return false;
        __try {
            auto* ucnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(ctrl) + 0x08);
            LONG cur = *ucnt;
            while (cur > 0) {
                const LONG prev = InterlockedCompareExchange(ucnt, cur + 1, cur);
                if (prev == cur) return true;
                cur = prev;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void release_strong_ctrl_seh(void* ctrl) noexcept {
        if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return;
        __try {
            auto* ucnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(ctrl) + 0x08);
            if (InterlockedExchangeAdd(ucnt, -1) == 1) {
                void** vtbl = *reinterpret_cast<void***>(ctrl);
                using DisposeFn = void(__fastcall*)(void*);
                if (vtbl && vtbl[1]) reinterpret_cast<DisposeFn>(vtbl[1])(ctrl);
                auto* wcnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(ctrl) + 0x0C);
                if (InterlockedExchangeAdd(wcnt, -1) == 1) {
                    using DestroyFn = void(__fastcall*)(void*);
                    if (vtbl && vtbl[2]) reinterpret_cast<DestroyFn>(vtbl[2])(ctrl);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static void release_tier2_offscreen(AuxState* ax) noexcept {
        if (!ax) return;
        BoostSharedPtr sp = ax->tier2_off_sp;
        ax->tier2_off_sp = { nullptr, nullptr };
        ax->tier2_off_w  = 0;
        ax->tier2_off_h  = 0;
        if (sp.ctrl) {
            if (ax->fn_sp_dtor) {
                __try { ax->fn_sp_dtor(&sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            } else {
                release_strong_ctrl_seh(sp.ctrl);
            }
        }
    }

    static void release_all_mip_refs(AuxState* ax) noexcept {
        if (!ax) return;
        std::vector<void*> to_release;
        {
            std::lock_guard<std::mutex> lk(ax->mip_mtx);
            for (auto& kv : ax->mip_refs) {
                if (kv.second.main_mip.ctrl) to_release.push_back(kv.second.main_mip.ctrl);
                if (kv.second.nav_mip.ctrl)  to_release.push_back(kv.second.nav_mip.ctrl);
                if (kv.second.lm_ctrl)       to_release.push_back(kv.second.lm_ctrl);
            }
            ax->mip_refs.clear();
        }
        for (void* c : to_release) {
            release_weak_ctrl_seh(c);
        }
    }

    static bool extract_renderer_mip_info_seh(
        const void*     canvas_view_renderer,
        const void*     canvas_dc,
        const uint8_t*& out_root,
        void*&          out_lm_px,
        void*&          out_lm_ctrl,
        void*&          out_mc_px,
        void*&          out_mc_ctrl,
        int32_t&        out_mip_lvl,
        int64_t&        out_view_area
    ) noexcept {
        out_root = nullptr; out_lm_px = nullptr; out_lm_ctrl = nullptr;
        out_mc_px = nullptr; out_mc_ctrl = nullptr;
        out_mip_lvl = 0; out_view_area = 0;
        __try {
            const auto* r  = reinterpret_cast<const uint8_t*>(canvas_view_renderer);
            const auto* dc = reinterpret_cast<const uint8_t*>(canvas_dc);
            auto* lm_px   = *reinterpret_cast<uint8_t* const*>(r + 0x18);
            auto* lm_ctrl = *reinterpret_cast<uint8_t* const*>(r + 0x20);
            if (!lm_px || !lm_ctrl || reinterpret_cast<uintptr_t>(lm_px) < 0x10000ULL ||
                reinterpret_cast<uintptr_t>(lm_ctrl) < 0x10000ULL) return false;
            if (*reinterpret_cast<const int32_t*>(lm_ctrl + 0x08) <= 0) return false;
            const auto* root = *reinterpret_cast<const uint8_t* const*>(lm_px + 0x08);
            if (!root || reinterpret_cast<uintptr_t>(root) < 0x10000ULL) return false;

            const int32_t use_alt = *reinterpret_cast<const int32_t*>(r + 0x132C);
            void* mc_px   = nullptr;
            void* mc_ctrl = nullptr;
            if (use_alt != 0) {
                mc_px   = *reinterpret_cast<void* const*>(r + 0x38u);
                mc_ctrl = *reinterpret_cast<void* const*>(r + 0x40u);
            }
            if (!mc_px || !mc_ctrl || reinterpret_cast<uintptr_t>(mc_px) < 0x10000ULL ||
                reinterpret_cast<uintptr_t>(mc_ctrl) < 0x10000ULL) {
                mc_px   = *reinterpret_cast<void* const*>(r + 0x28u);
                mc_ctrl = *reinterpret_cast<void* const*>(r + 0x30u);
            }
            if (!mc_px || !mc_ctrl || reinterpret_cast<uintptr_t>(mc_px) < 0x10000ULL ||
                reinterpret_cast<uintptr_t>(mc_ctrl) < 0x10000ULL) return false;
            const int32_t mip_lvl = *reinterpret_cast<const int32_t*>(r + 0x90);
            if (mip_lvl < 0 || mip_lvl > 12) return false;

            const int32_t* wrc = reinterpret_cast<const int32_t*>(dc + 8);
            const int32_t vw = wrc[2] - wrc[0];
            const int32_t vh = wrc[3] - wrc[1];
            out_root      = root;
            out_lm_px     = lm_px;
            out_lm_ctrl   = lm_ctrl;
            out_mc_px     = mc_px;
            out_mc_ctrl   = mc_ctrl;
            out_mip_lvl   = mip_lvl;
            out_view_area = (vw > 0 && vh > 0) ? (static_cast<int64_t>(vw) * static_cast<int64_t>(vh)) : 0;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    struct ClipMetadata {
        std::vector<ClipLayerExternalMap> layers;
        std::wstring                      recovery_file_path;
        std::wstring                      recovery_canvas_name;
        bool                              has_recovery_info = false;
    };

    // Verify that a .clip file has been completely finalized by CSP's outer chunk writer:
    //   1) Valid CSFCHUNK + CHNKHead header with non-zero CHNKSQLi offset (>= 0x50)
    //   2) Valid CHNKSQLi header + full SQLite payload present on disk
    //   3) Trailing CHNKFoot marker present right after CHNKSQLi (proves backpatch + flush finished!)
    static bool is_clip_finalized_with_sqli(const std::wstring& clip_path) noexcept {
        if (clip_path.empty()) return false;
        HANDLE h = CreateFileW(
            clip_path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
        );
        if (h == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER fsz{};
        uint8_t hdr[80]{};
        DWORD got = 0;
        if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 96LL ||
            !ReadFile(h, hdr, sizeof(hdr), &got, nullptr) || got < 64u ||
            std::memcmp(hdr, "CSFCHUNK", 8) != 0 || std::memcmp(hdr + 24, "CHNKHead", 8) != 0) {
            CloseHandle(h);
            return false;
        }
        const uint64_t sqli_off = clip_be::read64(hdr + 0x30);
        if (sqli_off < 0x50ULL || sqli_off + 32ULL > static_cast<uint64_t>(fsz.QuadPart)) {
            CloseHandle(h);
            return false;
        }
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(sqli_off);
        uint8_t sq_hdr[16]{};
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN) ||
            !ReadFile(h, sq_hdr, 16, &got, nullptr) || got != 16 ||
            std::memcmp(sq_hdr, "CHNKSQLi", 8) != 0) {
            CloseHandle(h);
            return false;
        }
        const uint64_t sq_len = clip_be::read64(sq_hdr + 8);
        if (sq_len < 100u || sq_len > (256ULL << 20)) {
            CloseHandle(h);
            return false;
        }
        const uint64_t foot_off = sqli_off + 16ULL + sq_len;
        if (foot_off + 16ULL > static_cast<uint64_t>(fsz.QuadPart)) {
            CloseHandle(h);
            return false;
        }
        li.QuadPart = static_cast<LONGLONG>(foot_off);
        uint8_t foot[16]{};
        const bool ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) &&
                        ReadFile(h, foot, 16, &got, nullptr) && got == 16 &&
                        std::memcmp(foot, "CHNKFoot", 8) == 0;
        CloseHandle(h);
        return ok;
    }

    // Stream ONLY CHNKHead + CHNKSQLi from any .clip file into a unique %TEMP% SQLite file:
    //   1) Fixes the fatal `_PW_ID` vs `MainId` JOIN bug (real CSP .clip tables have BOTH
    //      `_PW_ID` row indices AND `MainId` foreign-key entity IDs; prefer `MainId` first!).
    //   2) Extracts `RecoveryInfo(FilePath, CanvasName)` so CSP RecoveryBackup checkpoints are
    //      always attributed to the exact source document (including brand-new unsaved canvases!).
    static bool extract_clip_metadata(const std::wstring& clip_path, ClipMetadata& out) {
        out = {};
        const auto& sq = WinSqlite3Api::get();
        if (!sq.ready()) return false;

        HANDLE h = CreateFileW(
            clip_path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
        );
        if (h == INVALID_HANDLE_VALUE) return false;

        uint8_t hdr[80]{};
        DWORD got = 0;
        if (!ReadFile(h, hdr, sizeof(hdr), &got, nullptr) || got < 64u ||
            std::memcmp(hdr, "CSFCHUNK", 8) != 0 || std::memcmp(hdr + 24, "CHNKHead", 8) != 0) {
            CloseHandle(h);
            return false;
        }
        const uint64_t sqli_off = clip_be::read64(hdr + 0x30);
        if (sqli_off < 0x50ULL) { CloseHandle(h); return false; }
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(sqli_off);
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) { CloseHandle(h); return false; }

        uint8_t sq_hdr[16]{};
        if (!ReadFile(h, sq_hdr, 16, &got, nullptr) || got != 16 || std::memcmp(sq_hdr, "CHNKSQLi", 8) != 0) {
            CloseHandle(h);
            return false;
        }
        const uint64_t sq_len = clip_be::read64(sq_hdr + 8);
        if (sq_len < 100u || sq_len > (256ULL << 20)) { CloseHandle(h); return false; }

        std::vector<uint8_t> sq_bytes(static_cast<size_t>(sq_len));
        size_t off = 0;
        while (off < sq_bytes.size()) {
            const DWORD want = static_cast<DWORD>(std::min<size_t>(sq_bytes.size() - off, 8u * 1024u * 1024u));
            if (!ReadFile(h, sq_bytes.data() + off, want, &got, nullptr) || got == 0) {
                CloseHandle(h);
                return false;
            }
            off += got;
        }
        CloseHandle(h);

        // Write extracted SQLite bytes to a unique %TEMP% path (never beside user/CSP .clip files!)
        static std::atomic<uint32_t> s_meta_seq{0};
        wchar_t tmp_dir[MAX_PATH]{};
        const DWORD tlen = GetTempPathW(MAX_PATH, tmp_dir);
        wchar_t tmp_name[96]{};
        std::swprintf(
            tmp_name, 96, L"csp_turbo_meta_%u_%u_%u.sqlite",
            static_cast<unsigned>(GetCurrentProcessId()),
            static_cast<unsigned>(GetCurrentThreadId()),
            static_cast<unsigned>(s_meta_seq.fetch_add(1, std::memory_order_relaxed))
        );
        const std::wstring tmp_db = (tlen > 0 && tlen < MAX_PATH)
            ? (std::wstring(tmp_dir) + tmp_name)
            : (clip_path + L".meta.tmp.sqlite");

        if (!write_file_bytes(tmp_db, sq_bytes.data(), sq_bytes.size())) return false;

        bool opened_ok = false;
        void* db = nullptr;
        const std::string tmp_u8 = wide_to_utf8(tmp_db);
        if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db) {
            opened_ok = true;
            auto has_col = [&](const char* tbl, const char* col) -> bool {
                std::string q = std::string("PRAGMA table_info(") + tbl + ");";
                void* st = nullptr;
                bool found = false;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* name = sq.column_text(st, 1);
                        if (name && std::strcmp(reinterpret_cast<const char*>(name), col) == 0) {
                            found = true;
                            break;
                        }
                    }
                    sq.finalize(st);
                }
                return found;
            };

            // CRITICAL: Real CSP .clip files have BOTH `_PW_ID` (1..N row number) AND `MainId`
            // (entity ID referenced by LayerRenderMipmap / BaseMipmapInfo / Offscreen)!
            // Always prefer `MainId` first, falling back to `_PW_ID` only for minimal synthetic schemas.
            const char* lay_id = has_col("Layer", "MainId")      ? "MainId" : (has_col("Layer", "_PW_ID")      ? "_PW_ID" : nullptr);
            const char* mip_id = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
            const char* mi_id  = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
            const char* off_id = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
            const char* msk_col = has_col("Layer", "LayerLayerMaskMipmap") ? "LayerLayerMaskMipmap"
                                : (has_col("Layer", "LayerMaskMipmap") ? "LayerMaskMipmap" : nullptr);
            const bool has_mm_lid = has_col("Mipmap", "LayerId");
            const bool has_mi_lid = has_col("MipmapInfo", "LayerId");
            const bool has_of_lid = has_col("Offscreen", "LayerId");
            const bool has_attr_c = has_col("Offscreen", "Attribute");
            const bool has_rox_c  = has_col("Layer", "LayerRenderOffscrOffsetX") && has_col("Layer", "LayerRenderOffscrOffsetY");
            const bool has_mox_c  = has_col("Layer", "LayerMaskOffscrOffsetX") && has_col("Layer", "LayerMaskOffscrOffsetY");
            const auto lid_cond = [&](const char* alias, bool has_lid) -> std::string {
                if (!has_lid || !lay_id) return std::string();
                return std::string(" AND (") + alias + ".LayerId IS NULL OR " + alias + ".LayerId = 0 OR " + alias + ".LayerId = l." + lay_id + ")";
            };

            if (mip_id && mi_id && off_id &&
                has_col("Layer", "LayerUuid") && has_col("Layer", "LayerRenderMipmap") &&
                has_col("Mipmap", "BaseMipmapInfo") && has_col("Offscreen", "BlockData")) {
                std::string sql =
                    std::string("SELECT l.LayerUuid, CAST(or1.BlockData AS TEXT), ") +
                    (msk_col ? "CAST(om1.BlockData AS TEXT), " : "NULL, ") +
                    (has_attr_c ? "or1.Attribute, " : "NULL, ") +
                    ((msk_col && has_attr_c) ? "om1.Attribute, " : "NULL, ") +
                    (has_rox_c ? "COALESCE(l.LayerRenderOffscrOffsetX,0), COALESCE(l.LayerRenderOffscrOffsetY,0), " : "0, 0, ") +
                    (has_mox_c ? "COALESCE(l.LayerMaskOffscrOffsetX,0), COALESCE(l.LayerMaskOffscrOffsetY,0), " : "0, 0, ") +
                    "l.rowid "
                    "FROM Layer l "
                    "LEFT JOIN Mipmap mr ON mr." + mip_id + " = l.LayerRenderMipmap" + lid_cond("mr", has_mm_lid) + " "
                    "LEFT JOIN MipmapInfo mir ON mir." + mi_id + " = mr.BaseMipmapInfo" + lid_cond("mir", has_mi_lid) + " "
                    "LEFT JOIN Offscreen or1 ON or1." + off_id + " = mir.Offscreen" + lid_cond("or1", has_of_lid) + " ";
                if (msk_col) {
                    sql += std::string("LEFT JOIN Mipmap mm ON mm.") + mip_id + " = l." + msk_col + lid_cond("mm", has_mm_lid) + " "
                           "LEFT JOIN MipmapInfo mim ON mim." + mi_id + " = mm.BaseMipmapInfo" + lid_cond("mim", has_mi_lid) + " "
                           "LEFT JOIN Offscreen om1 ON om1." + off_id + " = mim.Offscreen" + lid_cond("om1", has_of_lid) + " ";
                }
                sql += "ORDER BY l.rowid ASC, or1.rowid ASC";
                if (msk_col) sql += ", om1.rowid ASC";
                sql += ";";

                void* st = nullptr;
                if (sq.prepare_v2(db, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    static constexpr char kHex[] = "0123456789ABCDEF";
                    std::unordered_set<int64_t> seen_lrowids;
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        if (!seen_lrowids.insert(sq.column_int64(st, 9)).second) continue;
                        ClipLayerExternalMap row{};
                        const int t0 = sq.column_type ? sq.column_type(st, 0) : WinSqlite3Api::kTypeBlob;
                        if (t0 == WinSqlite3Api::kTypeBlob) {
                            const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 0));
                            const int bn  = sq.column_bytes(st, 0);
                            if (b && bn == 16) {
                                row.layer_uuid_hex.reserve(32);
                                for (int i = 0; i < 16; ++i) {
                                    row.layer_uuid_hex.push_back(kHex[(b[i] >> 4) & 0xFu]);
                                    row.layer_uuid_hex.push_back(kHex[b[i] & 0xFu]);
                                }
                            }
                        } else if (t0 != WinSqlite3Api::kTypeNull) {
                            const auto* s = sq.column_text(st, 0);
                            if (s) {
                                for (const char* p = reinterpret_cast<const char*>(s); *p; ++p) {
                                    if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                                        row.layer_uuid_hex.push_back(static_cast<char>((*p >= 'a' && *p <= 'f') ? (*p - 32) : *p));
                                    }
                                }
                            }
                        }
                        const auto* r_ext = sq.column_text(st, 1);
                        if (r_ext && std::strlen(reinterpret_cast<const char*>(r_ext)) == 40u) {
                            row.render_ext_id = reinterpret_cast<const char*>(r_ext);
                        }
                        const auto* m_ext = sq.column_text(st, 2);
                        if (m_ext && std::strlen(reinterpret_cast<const char*>(m_ext)) == 40u) {
                            row.mask_ext_id = reinterpret_cast<const char*>(m_ext);
                        }
                        if (const auto* ra = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 3))) {
                            const int rn = sq.column_bytes(st, 3);
                            ClipOffscreenAttrInfo ai{};
                            if (rn >= 160 && parse_clip_offscreen_attribute(ra, static_cast<size_t>(rn), ai) && ai.valid) {
                                row.render_tx = ai.tiles_x;
                                row.render_ty = ai.tiles_y;
                            }
                        }
                        if (const auto* ma = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 4))) {
                            const int mn = sq.column_bytes(st, 4);
                            ClipOffscreenAttrInfo ai{};
                            if (mn >= 160 && parse_clip_offscreen_attribute(ma, static_cast<size_t>(mn), ai) && ai.valid) {
                                row.mask_tx = ai.tiles_x;
                                row.mask_ty = ai.tiles_y;
                            }
                        }
                        row.render_off_ox = sq.column_int(st, 5);
                        row.render_off_oy = sq.column_int(st, 6);
                        row.mask_off_ox   = sq.column_int(st, 7);
                        row.mask_off_oy   = sq.column_int(st, 8);
                        if (!row.layer_uuid_hex.empty() && (!row.render_ext_id.empty() || !row.mask_ext_id.empty())) {
                            out.layers.push_back(std::move(row));
                        }
                    }
                    sq.finalize(st);
                }
            }

            // Read CSP RecoveryInfo(FilePath, CanvasName) if present (present in RecoveryBackup .clip files!)
            const bool has_rec_fp = has_col("RecoveryInfo", "FilePath");
            const bool has_rec_cn = has_col("RecoveryInfo", "CanvasName");
            if (has_rec_fp || has_rec_cn) {
                std::string rsql = std::string("SELECT ") +
                    (has_rec_fp ? "COALESCE(CAST(FilePath AS TEXT), '')" : "''") + ", " +
                    (has_rec_cn ? "COALESCE(CAST(CanvasName AS TEXT), '')" : "''") +
                    " FROM RecoveryInfo LIMIT 1;";
                void* rst = nullptr;
                if (sq.prepare_v2(db, rsql.c_str(), -1, &rst, nullptr) == WinSqlite3Api::kOk && rst) {
                    if (sq.step(rst) == WinSqlite3Api::kRow) {
                        out.has_recovery_info = true;
                        if (const auto* fp = sq.column_text(rst, 0)) {
                            out.recovery_file_path = utf8_to_wide(reinterpret_cast<const char*>(fp));
                        }
                        if (const auto* cn = sq.column_text(rst, 1)) {
                            out.recovery_canvas_name = utf8_to_wide(reinterpret_cast<const char*>(cn));
                        }
                    }
                    sq.finalize(rst);
                }
            }

            sq.close_v2(db);
        }
        DeleteFileW(tmp_db.c_str());
        return opened_ok;
    }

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
            // Verified on CSP 5.2.1.0 (0x142340F2B): LayerLayerMaskMipmap is directly at layer + 0xC8;
            // keep legacy layer + 0x98 -> +0xB8 fallback for older builds / synthetic mocks.
            const auto* msk_mip = *reinterpret_cast<const uint8_t* const*>(layer + 0xC8);
            bool got_mask = false;
            if (msk_mip && reinterpret_cast<uintptr_t>(msk_mip) >= 0x10000ULL) {
                got_mask = read_mipmap_offscreen_pod_seh(msk_mip, out.mask_os, out.mask_beg, out.mask_end, out.mask_tx, out.mask_ty);
            }
            if (!got_mask) {
                const auto* msk_obj = *reinterpret_cast<const uint8_t* const*>(layer + 0x98);
                if (msk_obj && reinterpret_cast<uintptr_t>(msk_obj) >= 0x10000ULL) {
                    const auto* msk_mip2 = *reinterpret_cast<const uint8_t* const*>(msk_obj + 0xB8);
                    if (msk_mip2 && reinterpret_cast<uintptr_t>(msk_mip2) >= 0x10000ULL) {
                        read_mipmap_offscreen_pod_seh(msk_mip2, out.mask_os, out.mask_beg, out.mask_end, out.mask_tx, out.mask_ty);
                    }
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
            if (!b && !e) return true; // Ordinary childless leaf layer
            if (!b || !e || e < b || reinterpret_cast<uintptr_t>(b) < 0x10000ULL) return false;
            const ptrdiff_t n = e - b;
            if (n == 0) return true; // Ordinary empty vector on leaf/empty folder
            if (n < 0 || n > 4096) return false;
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

    static void uuid16_to_ascii_hex_buf(const uint8_t u[16], char out[33]) noexcept {
        static constexpr char kHex[] = "0123456789ABCDEF";
        for (int i = 0; i < 16; ++i) {
            out[i * 2]     = kHex[(u[i] >> 4) & 0xFu];
            out[i * 2 + 1] = kHex[u[i] & 0xFu];
        }
        out[32] = '\0';
    }

    static std::string uuid16_to_ascii_hex(const uint8_t u[16]) {
        char buf[33]{};
        uuid16_to_ascii_hex_buf(u, buf);
        return std::string(buf, 32u);
    }

    static __forceinline bool read_mipmap_offscreen_unchecked(
        const uint8_t* mipmap,
        const uint8_t*& out_os,
        uintptr_t& out_beg,
        uintptr_t& out_end,
        uint32_t& out_tx,
        uint32_t& out_ty
    ) noexcept {
        if (!mipmap || reinterpret_cast<uintptr_t>(mipmap) < 0x10000ULL) return false;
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
    }

    static __forceinline uint8_t map_csp_kind_to_clip_node_kind(CspLayerKind k, bool is_folder_node, int32_t depth) noexcept {
        if (depth == 0) return kClipNodeFolder;
        if (k == CspLayerKind::AnimationFolder) return kClipNodeAnimFolder;
        if (is_folder_node) return kClipNodeFolder;
        switch (k) {
            case CspLayerKind::Raster:  return kClipNodeRaster;
            case CspLayerKind::Folder:  return kClipNodeFolder;
            case CspLayerKind::Paper:   return kClipNodePaper;
            case CspLayerKind::Vector:  return kClipNodeVector;
            case CspLayerKind::Layer3D: return kClipNodeLayer3D;
            case CspLayerKind::Text:    return kClipNodeText;
            default:                    return kClipNodeOtherNonRaster;
        }
    }

    static __forceinline uint64_t mix_ordered_topo_hash(uint64_t h, uint64_t u0, uint64_t u1, int32_t depth) noexcept {
        if (h == 0ULL) h = 14695981039346656037ULL;
        h ^= u0 + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h *= 1099511628211ULL;
        h ^= u1 + 0xBF58476D1CE4E5B9ULL + (h << 6) + (h >> 2);
        h *= 1099511628211ULL;
        h ^= static_cast<uint64_t>(depth) + 0x94D049BB133111EBULL;
        h *= 1099511628211ULL;
        return h ? h : 1ULL;
    }

    static __forceinline void read_offscreen_geom_unchecked(
        const uint8_t* os, uintptr_t /*b0*/,
        uint32_t& out_w, uint32_t& out_h,
        uint32_t& out_tw, uint32_t& out_th,
        uint32_t& out_raw_len, uint32_t& out_is_1bit_mono
    ) noexcept {
        out_w = out_h = out_raw_len = out_is_1bit_mono = 0u;
        out_tw = out_th = 256u;
        if (!os || reinterpret_cast<uintptr_t>(os) < 0x10000ULL) return;
        out_w  = *reinterpret_cast<const uint32_t*>(os + 0x60);
        out_h  = *reinterpret_cast<const uint32_t*>(os + 0x64);
        const uint32_t abpp = *reinterpret_cast<const uint32_t*>(os + 0x9C);
        const uint32_t rbpp = *reinterpret_cast<const uint32_t*>(os + 0xA0);
        const uint32_t tw   = *reinterpret_cast<const uint32_t*>(os + 0xC0);
        const uint32_t th   = *reinterpret_cast<const uint32_t*>(os + 0xC4);
        out_tw = (tw >= 16u && tw <= 1024u) ? tw : 256u;
        out_th = (th >= 16u && th <= 1024u) ? th : 256u;
        out_is_1bit_mono = (*reinterpret_cast<const uint32_t*>(os + 0xD0) != 0u) ? 1u : 0u;
        if ((abpp + rbpp) > 0u && (abpp + rbpp) <= 16u) {
            const uint32_t row_1ch = (out_is_1bit_mono != 0u) ? ((out_tw + 7u) / 8u) : out_tw;
            out_raw_len = row_1ch * out_th * (abpp + rbpp);
        }
    }

    static __forceinline void read_layer_tree_pod_unchecked(
        const uint8_t*                node,
        const uint8_t                 uuid16[16],
        int32_t                       depth,
        int32_t                       parent_pod_idx,
        bool                          is_folder_node,
        CspLayerKind                  ckind,
        uint32_t                      folder_flags,
        AuxState*                     ax,
        AuxState::RawLayerTreeNodePod& pod,
        wchar_t*                      name_arena = nullptr,
        size_t                        name_arena_cap = 0u,
        size_t*                       name_arena_used = nullptr
    ) noexcept {
        std::memcpy(pod.uuid16, uuid16, 16u);
        pod.parent_idx        = parent_pod_idx;
        pod.kind              = map_csp_kind_to_clip_node_kind(ckind, is_folder_node, depth);
        pod.flags             = 0u;
        pod.pad0_             = 0u;
        pod.name_len          = 0u;
        pod.pad1_             = 0u;
        pod.name_off          = 0u;
        pod.draw_color_enable = 0u;
        pod.draw_main_r = pod.draw_main_g = pod.draw_main_b = 0u;
        pod.draw_sub_r  = pod.draw_sub_g  = pod.draw_sub_b  = 0u;
        pod.expr_index  = 0;
        pod.expr_black  = 1;
        pod.expr_white  = 1;
        pod.r_w = pod.r_h = pod.r_tx = pod.r_ty = pod.r_raw_len = pod.r_is_1bit_mono = 0u;
        pod.m_w = pod.m_h = pod.m_tx = pod.m_ty = pod.m_raw_len = 0u;
        pod.r_tw = pod.r_th = pod.m_tw = pod.m_th = 256u;

        if (*reinterpret_cast<const int32_t*>(node + 0x130 + 0x18) > 0 && name_arena && name_arena_used) {
            wchar_t tmp_name[256];
            size_t nlen = 0u;
            if (read_pwstring_pod_seh(node + 0x130, tmp_name, 256u, nlen) && nlen > 0u) {
                const size_t clamped = std::min<size_t>(nlen, 255u);
                const size_t avail = (*name_arena_used < name_arena_cap) ? (name_arena_cap - *name_arena_used) : 0u;
                const size_t store = std::min<size_t>(clamped, avail);
                if (store > 0u) {
                    pod.name_off = static_cast<uint32_t>(*name_arena_used);
                    pod.name_len = static_cast<uint16_t>(store);
                    std::memcpy(name_arena + *name_arena_used, tmp_name, store * sizeof(wchar_t));
                    *name_arena_used += store;
                }
            }
        }
        pod.layer_type       = *reinterpret_cast<const uint32_t*>(node + 0x160);
        pod.is_selected      = (*reinterpret_cast<const uint32_t*>(node + 0x16C) != 0u) ? 1u : 0u;
        pod.layer_visibility = *reinterpret_cast<const uint32_t*>(node + 0x170);
        pod.layer_lock       = *reinterpret_cast<const uint32_t*>(node + 0x174);
        pod.layer_clip       = *reinterpret_cast<const uint32_t*>(node + 0x178);
        pod.layer_masking    = *reinterpret_cast<const uint32_t*>(node + 0x17C);
        pod.offset_x         = *reinterpret_cast<const int32_t*>(node + 0x180);
        pod.offset_y         = *reinterpret_cast<const int32_t*>(node + 0x184);
        pod.render_off_x     = *reinterpret_cast<const int32_t*>(node + 0x188);
        pod.render_off_y     = *reinterpret_cast<const int32_t*>(node + 0x18C);
        pod.mask_off_x       = *reinterpret_cast<const int32_t*>(node + 0x190);
        pod.mask_off_y       = *reinterpret_cast<const int32_t*>(node + 0x194);
        pod.mask_offscr_x    = *reinterpret_cast<const int32_t*>(node + 0x198);
        pod.mask_offscr_y    = *reinterpret_cast<const int32_t*>(node + 0x19C);
        pod.opacity          = *reinterpret_cast<const int32_t*>(node + 0x1A0);
        pod.blend_mode       = *reinterpret_cast<const int32_t*>(node + 0x1A4);
        pod.layer_folder     = folder_flags;

        if (is_folder_node && depth > 0 && pod.blend_mode == 0 && ax && ax->fn_is_passthrough) {
            if (ax->fn_is_passthrough(const_cast<uint8_t*>(node)) != 0) {
                pod.blend_mode = 30;
            }
        }

        const size_t pal_off = g_csp_structs.pwlayer_folder_flags - 0x14u;
        pod.use_palette_color = *reinterpret_cast<const uint32_t*>(node + pal_off);
        pod.pal_r             = *reinterpret_cast<const uint32_t*>(node + pal_off + 0x04u);
        pod.pal_g             = *reinterpret_cast<const uint32_t*>(node + pal_off + 0x08u);
        pod.pal_b             = *reinterpret_cast<const uint32_t*>(node + pal_off + 0x0Cu);

        if (*reinterpret_cast<const uint8_t* const*>(node + 0x68) != nullptr) {
            int32_t v_draft = 0;
            if (pw_layer_get_ext_int32(node, 0x2Eu, v_draft) && v_draft != 0) {
                pod.flags |= kClipNodeFlagIsDraft;
            }
            int32_t v_dc = 0;
            if (pw_layer_get_ext_int32(node, 0x0Cu, v_dc) && v_dc != 0) {
                pod.draw_color_enable = 1u;
                if (ax && ax->fn_get_prop_color) {
                    uint32_t raw_m[3]{};
                    if (ax->fn_get_prop_color(const_cast<uint8_t*>(node), 0x0A, raw_m) != 0) {
                        pod.draw_main_r = raw_m[0];
                        pod.draw_main_g = raw_m[1];
                        pod.draw_main_b = raw_m[2];
                        pod.flags |= kClipNodeFlagHasDrawColor;
                    }
                    uint32_t raw_s[3]{};
                    if (ax->fn_get_prop_color(const_cast<uint8_t*>(node), 0x0B, raw_s) != 0) {
                        pod.draw_sub_r = raw_s[0];
                        pod.draw_sub_g = raw_s[1];
                        pod.draw_sub_b = raw_s[2];
                    }
                }
            }
            // Always read 0x5DD expression color even when DrawColorEnable (0x0C) != 0!
            if (const uint8_t* h5dd = pw_layer_find_ext_holder(node, 0x5DDu)) {
                pod.expr_index = *reinterpret_cast<const int32_t*>(h5dd + 0x08);
                pod.expr_black = *reinterpret_cast<const int32_t*>(h5dd + 0x0C);
                pod.expr_white = *reinterpret_cast<const int32_t*>(h5dd + 0x10);
                pod.flags |= kClipNodeFlagHas5dd;
            }
        }
    }

    static bool read_layer_tree_pod_seh(
        const uint8_t*                 node,
        const uint8_t                  uuid16[16],
        int32_t                        depth,
        int32_t                        parent_pod_idx,
        bool&                          out_is_folder,
        CspLayerKind&                  out_kind,
        AuxState*                      ax,
        AuxState::RawLayerTreeNodePod& pod,
        wchar_t*                       name_arena = nullptr,
        size_t                         name_arena_cap = 0u,
        size_t*                        name_arena_used = nullptr
    ) noexcept {
        out_is_folder = (depth == 0);
        out_kind = CspLayerKind::Raster;
        if (!node || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) return false;
        __try {
            if (depth > 0 && is_pw_layer_light_table(node)) return false;
            const uint32_t folder_flags = *reinterpret_cast<const uint32_t*>(node + g_csp_structs.pwlayer_folder_flags);
            out_is_folder = (depth == 0) || ((folder_flags & 1u) != 0u);
            out_kind = classify_pw_layer_kind(node);
            read_layer_tree_pod_unchecked(node, uuid16, depth, parent_pod_idx, out_is_folder, out_kind, folder_flags, ax, pod, name_arena, name_arena_cap, name_arena_used);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_offscreen_geom_seh(
        const uint8_t* os, uintptr_t b0,
        uint32_t& out_w, uint32_t& out_h,
        uint32_t& out_tw, uint32_t& out_th,
        uint32_t& out_raw_len, uint32_t& out_is_1bit_mono
    ) noexcept {
        __try {
            read_offscreen_geom_unchecked(os, b0, out_w, out_h, out_tw, out_th, out_raw_len, out_is_1bit_mono);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Single-SEH zero-allocation iterative pre-order DFS over CSP's live PWLayer tree.
    // Captures full pure-POD layer metadata and skips folder/non-raster composite caches!
    static bool walk_layers_collect_pod_fast_seh(
        const uint8_t*                 root,
        AuxState::WalkFramePod*        stack_buf,
        size_t                         stack_cap,
        AuxState::PodOffscreenSpan*    out_buf,
        size_t                         out_cap,
        size_t&                        out_count,
        uint64_t&                      topo_hash,
        uint32_t&                      layer_count,
        AuxState::RawLayerTreeNodePod* out_tree_buf = nullptr,
        size_t                         tree_cap = 0u,
        size_t*                        out_tree_count = nullptr,
        AuxState*                      ax = nullptr,
        uint32_t*                      out_folder_skips = nullptr,
        bool*                          out_truncated = nullptr,
        wchar_t*                       name_arena = nullptr,
        size_t                         name_arena_cap = 0u,
        size_t*                        out_name_used = nullptr
    ) noexcept {
        out_count = 0u;
        topo_hash = 0ULL;
        layer_count = 0u;
        if (out_tree_count) *out_tree_count = 0u;
        if (out_folder_skips) *out_folder_skips = 0u;
        if (out_truncated) *out_truncated = false;
        if (out_name_used) *out_name_used = 0u;
        if (!root || reinterpret_cast<uintptr_t>(root) < 0x10000ULL || !stack_buf || stack_cap == 0u) return false;
        const size_t off_uuid   = g_csp_structs.pwlayer_uuid_lo;
        const size_t off_cbeg   = g_csp_structs.pwlayer_children_beg;
        const size_t off_cend   = g_csp_structs.pwlayer_children_end;
        const size_t off_folder = g_csp_structs.pwlayer_folder_flags;
        size_t tree_cnt = 0u;
        uint32_t f_skips = 0u;
        bool truncated = false;
        __try {
            size_t sp = 0u;
            stack_buf[sp++] = AuxState::WalkFramePod{ root, 0, -1 };
            while (sp > 0u) {
                const AuxState::WalkFramePod fr = stack_buf[--sp];
                const uint8_t* node = fr.node;
                const int32_t depth = fr.depth;
                if (!node || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) {
                    continue;
                }
                if (depth > 24 || layer_count > 4096u) {
                    truncated = true;
                    continue;
                }
                const auto* ext_head = *reinterpret_cast<const uint8_t* const*>(node + 0x68);
                if (depth > 0 && ext_head && is_pw_layer_light_table(node)) {
                    continue;
                }
                ++layer_count;

                const uint32_t folder_flags = *reinterpret_cast<const uint32_t*>(node + off_folder);
                const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(node + off_cbeg);
                const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(node + off_cend);
                ptrdiff_t cnt = 0;
                if (cb && ce > cb && reinterpret_cast<uintptr_t>(cb) >= 0x10000ULL) {
                    const ptrdiff_t raw_cnt = ce - cb;
                    if (raw_cnt > 0 && raw_cnt <= 4096) cnt = raw_cnt;
                    else if (raw_cnt > 4096) truncated = true;
                }
                const bool is_folder_node = (depth == 0) || ((folder_flags & 1u) != 0u);
                const CspLayerKind ckind = ext_head
                    ? classify_pw_layer_kind(node)
                    : (is_folder_node ? CspLayerKind::Folder : CspLayerKind::Raster);

                uint8_t uuid16[16];
                std::memcpy(uuid16, node + off_uuid, 16u);
                uint64_t u0 = 0, u1 = 0;
                std::memcpy(&u0, uuid16, 8u);
                std::memcpy(&u1, uuid16 + 8u, 8u);
                topo_hash = mix_ordered_topo_hash(topo_hash, u0, u1, depth);

                int32_t cur_pod_idx = fr.parent_pod_idx;
                AuxState::RawLayerTreeNodePod* pod_ptr = nullptr;
                if (out_tree_buf && (depth == 0 || u0 != 0ULL || u1 != 0ULL)) {
                    if (tree_cnt < tree_cap) {
                        cur_pod_idx = static_cast<int32_t>(tree_cnt++);
                        pod_ptr = &out_tree_buf[cur_pod_idx];
                        read_layer_tree_pod_unchecked(node, uuid16, depth, fr.parent_pod_idx, is_folder_node, ckind, folder_flags, ax, *pod_ptr, name_arena, name_arena_cap, out_name_used);
                    } else {
                        truncated = true;
                    }
                }

                if (depth > 0 && (u0 != 0ULL || u1 != 0ULL)) {
                    const uint8_t* os = nullptr;
                    uintptr_t b0 = 0, b1 = 0;
                    uint32_t tx = 0, ty = 0;
                    const auto* ren_mip = *reinterpret_cast<const uint8_t* const*>(node + 0xB8);
                    const bool has_ren_os = read_mipmap_offscreen_unchecked(ren_mip, os, b0, b1, tx, ty);
                    if (has_ren_os) {
                        if (!is_folder_node && ckind == CspLayerKind::Raster) {
                            uint32_t ow = 0u, oh = 0u, otw = 256u, oth = 256u, oraw = 0u, o1b = 0u;
                            read_offscreen_geom_unchecked(os, b0, ow, oh, otw, oth, oraw, o1b);
                            if (pod_ptr) {
                                pod_ptr->flags |= kClipNodeFlagHasRenderOs;
                                if (o1b) pod_ptr->flags |= kClipNodeFlagIs1BitMono;
                                pod_ptr->r_w = ow; pod_ptr->r_h = oh;
                                pod_ptr->r_tx = tx; pod_ptr->r_ty = ty;
                                pod_ptr->r_tw = otw; pod_ptr->r_th = oth;
                                pod_ptr->r_raw_len = oraw; pod_ptr->r_is_1bit_mono = o1b;
                            }
                            if (out_count < out_cap) {
                                auto& dst = out_buf[out_count++];
                                dst.beg = b0; dst.end = b1; dst.offscreen = os;
                                std::memcpy(dst.uuid16, uuid16, 16u);
                                dst.tiles_x = tx; dst.tiles_y = ty;
                                dst.off_w = ow; dst.off_h = oh;
                                dst.off_ox = pod_ptr ? pod_ptr->render_off_x : *reinterpret_cast<const int32_t*>(node + 0x188);
                                dst.off_oy = pod_ptr ? pod_ptr->render_off_y : *reinterpret_cast<const int32_t*>(node + 0x18C);
                                dst.is_mask = false;
                            }
                        } else {
                            // Never index a folder/non-raster composite cache as a drawable raster layer!
                            ++f_skips;
                        }
                    }

                    bool got_mask = false;
                    const auto* msk_mip = *reinterpret_cast<const uint8_t* const*>(node + 0xC8);
                    if (read_mipmap_offscreen_unchecked(msk_mip, os, b0, b1, tx, ty)) {
                        got_mask = true;
                    } else {
                        const auto* msk_obj = *reinterpret_cast<const uint8_t* const*>(node + 0x98);
                        if (msk_obj && reinterpret_cast<uintptr_t>(msk_obj) >= 0x10000ULL) {
                            const auto* msk_mip2 = *reinterpret_cast<const uint8_t* const*>(msk_obj + 0xB8);
                            got_mask = read_mipmap_offscreen_unchecked(msk_mip2, os, b0, b1, tx, ty);
                        }
                    }
                    if (got_mask) {
                        uint32_t ow = 0u, oh = 0u, otw = 256u, oth = 256u, oraw = 0u, o1b = 0u;
                        read_offscreen_geom_unchecked(os, b0, ow, oh, otw, oth, oraw, o1b);
                        if (pod_ptr) {
                            pod_ptr->flags |= kClipNodeFlagHasMaskOs;
                            pod_ptr->m_w = ow; pod_ptr->m_h = oh;
                            pod_ptr->m_tx = tx; pod_ptr->m_ty = ty;
                            pod_ptr->m_tw = otw; pod_ptr->m_th = oth;
                            pod_ptr->m_raw_len = oraw;
                        }
                        if (out_count < out_cap) {
                            auto& dst = out_buf[out_count++];
                            dst.beg = b0; dst.end = b1; dst.offscreen = os;
                            std::memcpy(dst.uuid16, uuid16, 16u);
                            dst.tiles_x = tx; dst.tiles_y = ty;
                            dst.off_w = ow; dst.off_h = oh;
                            dst.off_ox = pod_ptr ? pod_ptr->mask_offscr_x : *reinterpret_cast<const int32_t*>(node + 0x198);
                            dst.off_oy = pod_ptr ? pod_ptr->mask_offscr_y : *reinterpret_cast<const int32_t*>(node + 0x19C);
                            dst.is_mask = true;
                        }
                    }
                }

                if (cnt > 0) {
                    // Push children in reverse so LIFO stack visits in exact pre-order (bottom-to-top)!
                    for (ptrdiff_t i = cnt - 1; i >= 0; --i) {
                        const auto* ch = reinterpret_cast<const uint8_t*>(cb[i].ptr);
                        if (ch && reinterpret_cast<uintptr_t>(ch) >= 0x10000ULL) {
                            if (sp < stack_cap) {
                                stack_buf[sp++] = AuxState::WalkFramePod{ ch, depth + 1, cur_pod_idx };
                            } else {
                                truncated = true;
                            }
                        }
                    }
                }
            }
            if (out_tree_count) *out_tree_count = tree_cnt;
            if (out_folder_skips) *out_folder_skips = f_skips;
            if (out_truncated) *out_truncated = truncated;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (out_truncated) *out_truncated = true;
            return false;
        }
    }

    // Per-node SEH fallback if fast single-SEH walk ever hits a transient invalid pointer
    static void walk_layers_collect_pod_safe(
        const uint8_t*                 root,
        AuxState::WalkFramePod*        stack_buf,
        size_t                         stack_cap,
        AuxState::PodOffscreenSpan*    out_buf,
        size_t                         out_cap,
        size_t&                        out_count,
        uint64_t&                      topo_hash,
        uint32_t&                      layer_count,
        AuxState::RawLayerTreeNodePod* out_tree_buf = nullptr,
        size_t                         tree_cap = 0u,
        size_t*                        out_tree_count = nullptr,
        AuxState*                      ax = nullptr,
        uint32_t*                      out_folder_skips = nullptr,
        bool*                          out_truncated = nullptr,
        wchar_t*                       name_arena = nullptr,
        size_t                         name_arena_cap = 0u,
        size_t*                        out_name_used = nullptr
    ) noexcept {
        out_count = 0u;
        topo_hash = 0ULL;
        layer_count = 0u;
        if (out_tree_count) *out_tree_count = 0u;
        if (out_folder_skips) *out_folder_skips = 0u;
        if (out_truncated) *out_truncated = false;
        if (out_name_used) *out_name_used = 0u;
        if (!root || !stack_buf || stack_cap == 0u) return;
        size_t tree_cnt = 0u;
        uint32_t f_skips = 0u;
        bool truncated = false;
        size_t sp = 0u;
        stack_buf[sp++] = AuxState::WalkFramePod{ root, 0, -1 };
        while (sp > 0u) {
            const AuxState::WalkFramePod fr = stack_buf[--sp];
            if (!fr.node) continue;
            if (fr.depth > 24 || layer_count > 4096u) { truncated = true; continue; }
            RawLayerEntry raw{};
            if (!read_layer_info_pod_seh(fr.node, raw)) { truncated = true; continue; }
            bool is_folder_node = (fr.depth == 0);
            CspLayerKind ckind = CspLayerKind::Raster;
            AuxState::RawLayerTreeNodePod tmp_pod{};
            if (!read_layer_tree_pod_seh(fr.node, raw.uuid16, fr.depth, fr.parent_pod_idx, is_folder_node, ckind, ax, tmp_pod, name_arena, name_arena_cap, out_name_used)) {
                truncated = true;
                continue;
            }
            ++layer_count;

            uint64_t u0 = 0, u1 = 0;
            std::memcpy(&u0, raw.uuid16, 8u);
            std::memcpy(&u1, raw.uuid16 + 8u, 8u);
            topo_hash = mix_ordered_topo_hash(topo_hash, u0, u1, fr.depth);

            int32_t cur_pod_idx = fr.parent_pod_idx;
            AuxState::RawLayerTreeNodePod* pod_ptr = nullptr;
            if (out_tree_buf && (fr.depth == 0 || u0 != 0ULL || u1 != 0ULL)) {
                if (tree_cnt < tree_cap) {
                    cur_pod_idx = static_cast<int32_t>(tree_cnt++);
                    out_tree_buf[cur_pod_idx] = tmp_pod;
                    pod_ptr = &out_tree_buf[cur_pod_idx];
                } else {
                    truncated = true;
                }
            }

            if (fr.depth > 0 && (u0 != 0ULL || u1 != 0ULL)) {
                if (raw.render_os && raw.render_beg < raw.render_end) {
                    if (!is_folder_node && ckind == CspLayerKind::Raster) {
                        uint32_t ow = 0u, oh = 0u, otw = 256u, oth = 256u, oraw = 0u, o1b = 0u;
                        read_offscreen_geom_seh(raw.render_os, raw.render_beg, ow, oh, otw, oth, oraw, o1b);
                        if (pod_ptr) {
                            pod_ptr->flags |= kClipNodeFlagHasRenderOs;
                            if (o1b) pod_ptr->flags |= kClipNodeFlagIs1BitMono;
                            pod_ptr->r_w = ow; pod_ptr->r_h = oh;
                            pod_ptr->r_tx = raw.render_tx; pod_ptr->r_ty = raw.render_ty;
                            pod_ptr->r_tw = otw; pod_ptr->r_th = oth;
                            pod_ptr->r_raw_len = oraw; pod_ptr->r_is_1bit_mono = o1b;
                        }
                        if (out_count < out_cap) {
                            auto& dst = out_buf[out_count++];
                            dst.beg = raw.render_beg; dst.end = raw.render_end; dst.offscreen = raw.render_os;
                            std::memcpy(dst.uuid16, raw.uuid16, 16u);
                            dst.tiles_x = raw.render_tx; dst.tiles_y = raw.render_ty;
                            dst.off_w = ow; dst.off_h = oh;
                            dst.off_ox = tmp_pod.render_off_x; dst.off_oy = tmp_pod.render_off_y;
                            dst.is_mask = false;
                        }
                    } else {
                        ++f_skips;
                    }
                }
                if (raw.mask_os && raw.mask_beg < raw.mask_end) {
                    uint32_t ow = 0u, oh = 0u, otw = 256u, oth = 256u, oraw = 0u, o1b = 0u;
                    read_offscreen_geom_seh(raw.mask_os, raw.mask_beg, ow, oh, otw, oth, oraw, o1b);
                    if (pod_ptr) {
                        pod_ptr->flags |= kClipNodeFlagHasMaskOs;
                        pod_ptr->m_w = ow; pod_ptr->m_h = oh;
                        pod_ptr->m_tx = raw.mask_tx; pod_ptr->m_ty = raw.mask_ty;
                        pod_ptr->m_tw = otw; pod_ptr->m_th = oth;
                        pod_ptr->m_raw_len = oraw;
                    }
                    if (out_count < out_cap) {
                        auto& dst = out_buf[out_count++];
                        dst.beg = raw.mask_beg; dst.end = raw.mask_end; dst.offscreen = raw.mask_os;
                        std::memcpy(dst.uuid16, raw.uuid16, 16u);
                        dst.tiles_x = raw.mask_tx; dst.tiles_y = raw.mask_ty;
                        dst.off_w = ow; dst.off_h = oh;
                        dst.off_ox = tmp_pod.mask_offscr_x; dst.off_oy = tmp_pod.mask_offscr_y;
                        dst.is_mask = true;
                    }
                }
            }
            const BoostSharedPtr* beg = nullptr;
            ptrdiff_t cnt = 0;
            if (!get_layer_children_pod_seh(fr.node, beg, cnt)) { truncated = true; continue; }
            for (ptrdiff_t i = cnt - 1; i >= 0; --i) {
                const uint8_t* ch = nullptr;
                if (!read_child_ptr_seh(beg, i, ch)) {
                    truncated = true;
                } else if (ch) {
                    if (sp < stack_cap) {
                        stack_buf[sp++] = AuxState::WalkFramePod{ ch, fr.depth + 1, cur_pod_idx };
                    } else {
                        truncated = true;
                    }
                }
            }
        }
        if (out_tree_count) *out_tree_count = tree_cnt;
        if (out_folder_skips) *out_folder_skips = f_skips;
        if (out_truncated) *out_truncated = truncated;
    }

    void walk_layers_collect(const uint8_t* node, int depth, std::vector<OffscreenSpan>& spans, uint64_t& topo_hash, uint32_t& layer_count) {
        if (!node || depth > 24 || layer_count > 4096) return;
        RawLayerEntry raw{};
        if (!read_layer_info_pod_seh(node, raw)) return;
        bool is_folder_node = (depth == 0);
        CspLayerKind ckind = CspLayerKind::Raster;
        AuxState::RawLayerTreeNodePod tmp_pod{};
        if (!read_layer_tree_pod_seh(node, raw.uuid16, depth, -1, is_folder_node, ckind, nullptr, tmp_pod)) {
            return;
        }
        ++layer_count;

        uint64_t u0 = 0, u1 = 0;
        std::memcpy(&u0, raw.uuid16, 8);
        std::memcpy(&u1, raw.uuid16 + 8, 8);
        topo_hash = mix_ordered_topo_hash(topo_hash, u0, u1, depth);

        if (depth > 0 && (u0 != 0 || u1 != 0)) {
            const std::string hex = uuid16_to_ascii_hex(raw.uuid16);
            if (raw.render_os && raw.render_beg < raw.render_end && !is_folder_node && ckind == CspLayerKind::Raster) {
                spans.push_back({ raw.render_beg, raw.render_end, raw.render_os, hex, false, raw.render_tx, raw.render_ty });
            }
            if (raw.mask_os && raw.mask_beg < raw.mask_end) {
                spans.push_back({ raw.mask_beg, raw.mask_end, raw.mask_os, hex, true, raw.mask_tx, raw.mask_ty });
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

    static const uint8_t* get_root_layer_from_canvas_model_seh(const void* cm) noexcept {
        if (!cm || reinterpret_cast<uintptr_t>(cm) < 0x10000ULL) return nullptr;
        __try {
            // Verified against PWCanvasModel::GetCurrentLayer (0x2A82BC0):
            // cm + 0x100 -> doc, doc + 0xA0 -> doc_data, doc_data + 0x88 -> PWLayerManager*, lm + 0x08 -> root PWLayer*
            const auto* p_cm = reinterpret_cast<const uint8_t*>(cm);
            const auto* doc  = *reinterpret_cast<const uint8_t* const*>(p_cm + 0x100);
            if (!doc || reinterpret_cast<uintptr_t>(doc) < 0x10000ULL) return nullptr;
            const auto* doc_data = *reinterpret_cast<const uint8_t* const*>(doc + 0xA0);
            if (!doc_data || reinterpret_cast<uintptr_t>(doc_data) < 0x10000ULL) return nullptr;
            const auto* lm = *reinterpret_cast<const uint8_t* const*>(doc_data + 0x88);
            if (!lm || reinterpret_cast<uintptr_t>(lm) < 0x10000ULL) return nullptr;
            const auto* root_ptr  = *reinterpret_cast<const uint8_t* const*>(lm + 0x08);
            const auto* root_ctrl = *reinterpret_cast<const uint8_t* const*>(lm + 0x10);
            if (!root_ptr || reinterpret_cast<uintptr_t>(root_ptr) < 0x10000ULL) return nullptr;
            if (root_ctrl && reinterpret_cast<uintptr_t>(root_ctrl) >= 0x10000ULL) {
                if (*reinterpret_cast<const int32_t*>(root_ctrl + 0x08) <= 0) return nullptr;
            }
            return root_ptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    static const uint8_t* get_active_canvas_root_via_urapp_seh(AuxState* ax, void*& out_cm) noexcept {
        out_cm = nullptr;
        if (!ax || !ax->fn_get_active_cm || !ax->app_ctx_slot) return nullptr;
        BoostSharedPtr cm_sp{ nullptr, nullptr };
        const uint8_t* root = nullptr;
        __try {
            void* app_ctx = *ax->app_ctx_slot;
            if (app_ctx) {
                void* ur_app = *reinterpret_cast<void* const*>(app_ctx);
                if (ur_app) {
                    ax->fn_get_active_cm(ur_app, &cm_sp);
                    if (cm_sp.ptr) {
                        out_cm = cm_sp.ptr;
                        root   = get_root_layer_from_canvas_model_seh(cm_sp.ptr);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            root = nullptr;
        }
        if (cm_sp.ctrl && ax->fn_sp_dtor) {
            __try { ax->fn_sp_dtor(&cm_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return root;
    }

    bool try_index_active_canvas_on_ui_thread() {
        auto ax = try_get_aux();
        const uint8_t* root = nullptr;
        if (ax) {
            void* live_cm = nullptr;
            root = get_active_canvas_root_via_urapp_seh(ax.get(), live_cm);
            if (live_cm) {
                ax->last_canvas_model.store(live_cm, std::memory_order_release);
            }
            if (!root) {
                void* cached_cm = ax->last_canvas_model.load(std::memory_order_acquire);
                if (cached_cm) {
                    root = get_root_layer_from_canvas_model_seh(cached_cm);
                }
            }
        }
        if (!root) return false;
        index_layer_tree_from_root(root);
        return true;
    }

    void index_layer_tree_from_root(const uint8_t* root) {
        if (!root) return;
        auto ax = get_aux();
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        static constexpr size_t kMaxWalkStack = 4096u;
        static constexpr size_t kMaxPodSpans  = 8192u;
        static constexpr size_t kMaxTreeNodes = 4096u;
        static constexpr size_t kMaxNameArena = 262144u;
        if (ax->scratch_walk_stack.size() < kMaxWalkStack) {
            ax->scratch_walk_stack.resize(kMaxWalkStack);
        }
        if (ax->scratch_pod_spans.size() < kMaxPodSpans) {
            ax->scratch_pod_spans.resize(kMaxPodSpans);
        }
        if (ax->scratch_tree_pods.size() < kMaxTreeNodes) {
            ax->scratch_tree_pods.resize(kMaxTreeNodes);
        }
        if (ax->scratch_name_arena.size() < kMaxNameArena) {
            ax->scratch_name_arena.resize(kMaxNameArena);
        }

        size_t n_spans = 0u;
        size_t n_tree  = 0u;
        size_t name_used = 0u;
        uint64_t topo_hash = 0ULL;
        uint32_t layer_count = 0u;
        uint32_t folder_skips = 0u;
        bool walk_truncated = false;
        if (!walk_layers_collect_pod_fast_seh(
                root,
                ax->scratch_walk_stack.data(), ax->scratch_walk_stack.size(),
                ax->scratch_pod_spans.data(), kMaxPodSpans,
                n_spans, topo_hash, layer_count,
                ax->scratch_tree_pods.data(), kMaxTreeNodes, &n_tree,
                ax.get(), &folder_skips, &walk_truncated,
                ax->scratch_name_arena.data(), kMaxNameArena, &name_used)) {
            walk_truncated = false;
            name_used = 0u;
            walk_layers_collect_pod_safe(
                root,
                ax->scratch_walk_stack.data(), ax->scratch_walk_stack.size(),
                ax->scratch_pod_spans.data(), kMaxPodSpans,
                n_spans, topo_hash, layer_count,
                ax->scratch_tree_pods.data(), kMaxTreeNodes, &n_tree,
                ax.get(), &folder_skips, &walk_truncated,
                ax->scratch_name_arena.data(), kMaxNameArena, &name_used);
        }
        if (folder_skips > ax->last_walk_folder_skips) {
            ax->diag_folder_spans_skipped.fetch_add(folder_skips - ax->last_walk_folder_skips, std::memory_order_relaxed);
        }
        ax->last_walk_folder_skips = folder_skips;

        AuxState::PodOffscreenSpan* const spans_beg = ax->scratch_pod_spans.data();
        bool spans_sorted = true;
        for (size_t si = 1u; si < n_spans; ++si) {
            if (spans_beg[si].beg < spans_beg[si - 1u].beg) {
                spans_sorted = false;
                break;
            }
        }
        if (!spans_sorted) {
            std::sort(spans_beg, spans_beg + n_spans,
                [](const AuxState::PodOffscreenSpan& a, const AuxState::PodOffscreenSpan& b) noexcept {
                    return a.beg < b.beg;
                });
        }

        const uint8_t* prev_root = ax->last_indexed_root.exchange(root, std::memory_order_acq_rel);
        ax->last_index_ms.store(GetTickCount64(), std::memory_order_relaxed);

        // Fast POD-level hash: skip CTLT v1 ASCII-hex serialization completely when tree metadata is unchanged!
        // F6: NEVER publish a tree snapshot from a truncated/partial walk so reconciliation cannot delete unvisited layers!
        std::array<uint8_t, 16> new_pod_hash{};
        std::array<uint8_t, 16> new_tree_hash{};
        bool have_tree_blob = false;
        bool pod_unchanged = false;
        size_t raw_tree_len = 0u;
        if (!walk_truncated && n_tree > 0u) {
            const uint32_t ncnt = static_cast<uint32_t>(std::min<size_t>(n_tree, 8192u));
            const auto* const pods = ax->scratch_tree_pods.data();
            const wchar_t* const name_arena = ax->scratch_name_arena.data();
            new_pod_hash = history_util::hash128_bytes(
                reinterpret_cast<const uint8_t*>(pods),
                static_cast<size_t>(ncnt) * sizeof(AuxState::RawLayerTreeNodePod));
            if (name_used > 0u) {
                const auto nh = history_util::hash128_bytes(
                    reinterpret_cast<const uint8_t*>(name_arena),
                    name_used * sizeof(wchar_t));
                uint8_t comb[32];
                std::memcpy(comb, new_pod_hash.data(), 16u);
                std::memcpy(comb + 16u, nh.data(), 16u);
                new_pod_hash = history_util::hash128_bytes(comb, 32u);
            }
            if (prev_root == root) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pod_unchanged = ax->has_latest_tree && ax->has_latest_pod_hash &&
                    (ax->latest_pod_hash == new_pod_hash);
            }
            if (!pod_unchanged) {
                size_t total_name_cap = 0u;
                char cur_hex[33]{};
                bool have_cur = false;
                for (uint32_t i = 0u; i < ncnt; ++i) {
                    if (pods[i].name_len > 0u) total_name_cap += 512u;
                    if (!have_cur && i > 0u && pods[i].is_selected) {
                        uuid16_to_ascii_hex_buf(pods[i].uuid16, cur_hex);
                        have_cur = true;
                    }
                }
                const size_t max_bytes = 64u + static_cast<size_t>(ncnt) * 217u + total_name_cap;
                if (ax->scratch_tree_raw_cap < max_bytes) {
                    const size_t new_cap = std::max<size_t>(max_bytes, 64u + kMaxTreeNodes * 217u);
                    ax->scratch_tree_raw.reset(new uint8_t[new_cap]);
                    ax->scratch_tree_raw_cap = new_cap;
                }
                uint8_t* const raw_beg = ax->scratch_tree_raw.get();
                uint8_t* dst = raw_beg;
                auto wr_u8  = [](uint8_t*& p, uint8_t v)  noexcept { *p++ = v; };
                auto wr_u16 = [](uint8_t*& p, uint16_t v) noexcept { std::memcpy(p, &v, 2u); p += 2u; };
                auto wr_u32 = [](uint8_t*& p, uint32_t v) noexcept { std::memcpy(p, &v, 4u); p += 4u; };
                auto wr_i32 = [](uint8_t*& p, int32_t v)  noexcept { std::memcpy(p, &v, 4u); p += 4u; };

                wr_u32(dst, 0x544C5443u);
                wr_u32(dst, 1u);
                wr_u32(dst, 0u);
                wr_u32(dst, 0u);
                const uint16_t cur_len = have_cur ? 32u : 0u;
                wr_u16(dst, cur_len);
                if (cur_len > 0u) {
                    std::memcpy(dst, cur_hex, 32u);
                    dst += 32u;
                }
                wr_u32(dst, ncnt);
                char hex[33]{};
                char name_u8[768];
                for (uint32_t i = 0u; i < ncnt; ++i) {
                    const auto& p = pods[i];
                    uuid16_to_ascii_hex_buf(p.uuid16, hex);
                    wr_u8(dst, 32u);
                    std::memcpy(dst, hex, 32u);
                    dst += 32u;
                    wr_i32(dst, p.parent_idx);
                    wr_u8(dst, p.kind);
                    wr_u8(dst, p.flags);
                    wr_u32(dst, p.layer_type);
                    wr_u32(dst, p.layer_folder);
                    wr_u32(dst, p.layer_visibility);
                    wr_u32(dst, p.layer_lock);
                    wr_u32(dst, p.layer_clip);
                    wr_u32(dst, p.layer_masking);
                    wr_i32(dst, p.opacity);
                    wr_i32(dst, p.blend_mode);
                    wr_i32(dst, p.offset_x);
                    wr_i32(dst, p.offset_y);
                    wr_i32(dst, p.render_off_x);
                    wr_i32(dst, p.render_off_y);
                    wr_i32(dst, p.mask_off_x);
                    wr_i32(dst, p.mask_off_y);
                    wr_i32(dst, p.mask_offscr_x);
                    wr_i32(dst, p.mask_offscr_y);
                    wr_u32(dst, p.use_palette_color);
                    wr_u32(dst, p.pal_r);
                    wr_u32(dst, p.pal_g);
                    wr_u32(dst, p.pal_b);
                    wr_u32(dst, p.draw_color_enable);
                    wr_u32(dst, p.draw_main_r);
                    wr_u32(dst, p.draw_main_g);
                    wr_u32(dst, p.draw_main_b);
                    wr_u32(dst, p.draw_sub_r);
                    wr_u32(dst, p.draw_sub_g);
                    wr_u32(dst, p.draw_sub_b);
                    wr_i32(dst, p.expr_index);
                    wr_i32(dst, p.expr_black);
                    wr_i32(dst, p.expr_white);
                    wr_u32(dst, p.r_w);
                    wr_u32(dst, p.r_h);
                    wr_u32(dst, p.r_tx);
                    wr_u32(dst, p.r_ty);
                    wr_u32(dst, p.r_raw_len);
                    wr_u32(dst, p.r_tw);
                    wr_u32(dst, p.r_th);
                    wr_u32(dst, p.m_w);
                    wr_u32(dst, p.m_h);
                    wr_u32(dst, p.m_tx);
                    wr_u32(dst, p.m_ty);
                    wr_u32(dst, p.m_raw_len);
                    wr_u32(dst, p.m_tw);
                    wr_u32(dst, p.m_th);
                    uint16_t nlen = 0u;
                    if (p.name_len > 0u && static_cast<size_t>(p.name_off) + p.name_len <= name_used) {
                        const int nb = WideCharToMultiByte(CP_UTF8, 0, name_arena + p.name_off, static_cast<int>(p.name_len), name_u8, static_cast<int>(sizeof(name_u8)), nullptr, nullptr);
                        if (nb > 0) nlen = static_cast<uint16_t>(std::min<int>(nb, 512));
                    }
                    wr_u16(dst, nlen);
                    if (nlen > 0u) {
                        std::memcpy(dst, name_u8, nlen);
                        dst += nlen;
                    }
                }
                raw_tree_len = static_cast<size_t>(dst - raw_beg);
                if (raw_tree_len >= 22u && raw_tree_len <= max_bytes) {
                    new_tree_hash = history_util::hash128_bytes(raw_beg, raw_tree_len);
                    have_tree_blob = true;
                }
            }
        }

        std::string cow_doc_id;
        int64_t cow_cp_id = 0;
        std::vector<AuxState::PodOffscreenSpan> cow_spans;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            const bool tree_changed = !pod_unchanged && have_tree_blob &&
                (!ax->has_latest_tree || ax->latest_tree_hash != new_tree_hash);
            const bool topo_changed = (last_topo_hash_ != topo_hash || last_layer_count_ != layer_count);
            // Flag structural_dirty_ when topology OR serialized tree metadata changed on the SAME canvas root!
            if (prev_root == root &&
                ((last_topo_hash_ != 0 && topo_changed) ||
                 (ax->has_latest_tree && tree_changed))) {
                structural_dirty_.store(true, std::memory_order_relaxed);
            }
            last_topo_hash_   = topo_hash;
            last_layer_count_ = layer_count;
            if (walk_truncated) {
                ax->has_latest_tree = false;
                ax->has_latest_pod_hash = false;
                ax->latest_tree_blob.clear();
            } else if (!pod_unchanged && have_tree_blob) {
                if (tree_changed) {
                    const uint8_t* const raw_beg = ax->scratch_tree_raw.get();
                    ax->latest_tree_blob.assign(raw_beg, raw_beg + raw_tree_len);
                    ax->latest_tree_hash = new_tree_hash;
                    ax->has_latest_tree  = true;
                }
                ax->latest_pod_hash = new_pod_hash;
                ax->has_latest_pod_hash = true;
            }
            // Copy sorted spans into pre-reserved pod_spans (ZERO heap allocs after warm-up, ZERO tail zero-init!)
            if (ax->pod_spans.capacity() < kMaxPodSpans) {
                ax->pod_spans.reserve(kMaxPodSpans);
            }
            ax->pod_spans.resize(n_spans);
            if (n_spans > 0u) {
                std::memcpy(ax->pod_spans.data(), spans_beg, n_spans * sizeof(AuxState::PodOffscreenSpan));
            }
            if (!offscreen_spans_.empty()) offscreen_spans_.clear();
            publish_emergency_spans_locked(ax.get());
            uint64_t cur_doc_ep = ax->doc_map_epoch.load(std::memory_order_acquire);
            if (prev_root != root || topo_changed) {
                cur_doc_ep = ax->doc_map_epoch.fetch_add(1, std::memory_order_release) + 1ULL;
            }

            // The spans above now belong to another canvas, so the drawing they are filed under has to change with them.
            if (prev_root != root) {
                std::string front_id;
                int64_t     front_cp = 0;
                resolve_matching_doc_id_locked(ax.get(), front_id, front_cp);
            }

            // Identify any brand-new / resized / re-origined spans to proactively CoW-seed
            // Skip cold O(docs*layers) scan when doc_layer_base_grid is empty or neither tree nor doc epoch changed!
            if (!ax->doc_layer_base_grid.empty() &&
                (prev_root != root || topo_changed || !pod_unchanged || ax->last_cow_checked_epoch != cur_doc_ep)) {
                ax->last_cow_checked_epoch = cur_doc_ep;
                resolve_matching_doc_id_locked(ax.get(), cow_doc_id, cow_cp_id);
                if (!cow_doc_id.empty() && cow_cp_id > 0) {
                    auto git = ax->doc_layer_base_grid.find(cow_doc_id);
                    if (git != ax->doc_layer_base_grid.end()) {
                        const auto& grid = git->second;
                        char hex[33]{};
                        std::string uhex(32u, '\0');
                        for (const auto& sp : ax->pod_spans) {
                            if (sp.beg == 0 || sp.end <= sp.beg) continue;
                            uuid16_to_ascii_hex_buf(sp.uuid16, hex);
                            std::memcpy(uhex.data(), hex, 32u);
                            auto eit = grid.find(uhex);
                            bool needs_seed = (eit == grid.end());
                            if (!needs_seed) {
                                const auto& g = eit->second;
                                if (sp.is_mask) {
                                    needs_seed = !g.has_mask || g.m_tx != sp.tiles_x || g.m_ty != sp.tiles_y ||
                                                 g.m_ox != sp.off_ox || g.m_oy != sp.off_oy;
                                } else {
                                    needs_seed = !g.has_render || g.r_tx != sp.tiles_x || g.r_ty != sp.tiles_y ||
                                                 g.r_ox != sp.off_ox || g.r_oy != sp.off_oy;
                                }
                            }
                            if (needs_seed) cow_spans.push_back(sp);
                        }
                    }
                }
            }
        }

        // Proactive CoW seeding for newly created, masked, or resized layers (capped <= 2048 tiles/span)
        if (!cow_spans.empty()) {
            if (ax->seeded_live_layers.size() > 8192u) ax->seeded_live_layers.clear();
            std::vector<uintptr_t> seed_buf(2048u, 0u);
            char hex[33]{};
            bool seeded_any = false;
            for (const auto& sp : cow_spans) {
                uuid16_to_ascii_hex_buf(sp.uuid16, hex);
                std::string stag = cow_doc_id + "|" + std::to_string(cow_cp_id) + "|" +
                    std::string(hex, 32u) + (sp.is_mask ? ":m|" : ":r|") +
                    std::to_string(sp.tiles_x) + "x" + std::to_string(sp.tiles_y) +
                    "@" + std::to_string(sp.off_ox) + "," + std::to_string(sp.off_oy);
                if (!ax->seeded_live_layers.insert(stag).second) continue;
                size_t scnt = 0u;
                collect_nonempty_span_tiles_seh(sp.beg, sp.end, seed_buf.data(), seed_buf.size(), scnt);
                for (size_t si = 0u; si < scnt; ++si) {
                    ax->pending_dirty_tes.push_back(seed_buf[si]);
                    seeded_any = true;
                }
                if (scnt > 0u) {
                    ax->diag_cow_seeded.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (seeded_any) {
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) {
                    SetTimer(mh, kTimerDebounce, 32u, nullptr);
                }
            }
        }

        QueryPerformanceCounter(&t1);
        if (freq.QuadPart > 0 && t1.QuadPart >= t0.QuadPart) {
            const uint32_t us = static_cast<uint32_t>(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
            uint32_t cur_max = ax->diag_tree_capture_us_max.load(std::memory_order_relaxed);
            while (us > cur_max && !ax->diag_tree_capture_us_max.compare_exchange_weak(cur_max, us, std::memory_order_relaxed)) {}
        }
    }

    void index_layer_tree_from_any_layer(const uint8_t* layer) {
        const uint8_t* root = layer;
        for (int i = 0; i < 24; ++i) {
            const uint8_t* par = nullptr;
            if (!get_layer_parent_pod_seh(root, par) || !par) break;
            root = par;
        }
        index_layer_tree_from_root(root);
    }

    struct RawTileSnapshotPod {
        uint32_t raw_len  = 0;
        uint32_t width    = 0;
        uint32_t height   = 0;
        uint32_t flags    = 0;
        void*    handle   = nullptr; // pointer to TileHandle slot (te + 0x38), NOT *(te + 0x38)!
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
            // Disassembly-verified (TileEntry::IsValidClean 0x1434D1980, WriteBlockData 0x1434D1F30,
            // TileEntry::LockRead 0x1434D1E00):
            //   - Bit 0x10000000 in [te+0x14] is IS_VALID_CLEAN (NOT empty!).
            //   - Tile is empty iff *(void**)(te + 0x38) == nullptr.
            //   - TileHandle::Lock takes `te + 0x38` (slot address), NEVER *(te + 0x38)!
            void* const tb_ptr = *reinterpret_cast<void* const*>(te + 0x38);
            out.handle   = const_cast<uint8_t*>(te) + 0x38;
            out.is_empty = (tb_ptr == nullptr);
            return out.width > 0 && out.width <= 1024 && out.height > 0 && out.height <= 1024 && out.raw_len <= (4u << 20);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static void collect_nonempty_span_tiles_seh(
        uintptr_t  beg,
        uintptr_t  end,
        uintptr_t* out_buf,
        size_t     out_cap,
        size_t&    out_cnt
    ) noexcept {
        out_cnt = 0u;
        if (beg < 0x10000ULL || end <= beg || ((end - beg) % 0x48u) != 0 || !out_buf || out_cap == 0u) return;
        const size_t n_tiles = std::min<size_t>((end - beg) / 0x48u, 2048u);
        __try {
            for (size_t i = 0u; i < n_tiles && out_cnt < out_cap; ++i) {
                const uintptr_t te = beg + i * 0x48u;
                void* const tb_ptr = *reinterpret_cast<void* const*>(te + 0x38);
                if (tb_ptr != nullptr) {
                    out_buf[out_cnt++] = te;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static bool safe_memcpy_seh(void* dst, const void* src, size_t len) noexcept {
        __try {
            std::memcpy(dst, src, len);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool copy_tile_pixels_from_te_seh(
        const uint8_t*        te,
        void*                 tile_handle_slot,
        uint8_t*              dst,
        uint32_t              len,
        TileEntryLockReadFn   fn_te_lock_read,
        TileEntryUnlockReadFn fn_te_unlock_read
    ) const noexcept {
        if (!dst || len == 0) return false;

        // Preferred path on live CSP: TileEntry::LockRead(te) acquires [te+0x2C] read lock + calls
        // TileHandle::Lock(te+0x38, mode=1 READ-ONLY), paired with TileEntry::UnlockRead(te).
        if (te && fn_te_lock_read && fn_te_unlock_read) {
            __try {
                if (*reinterpret_cast<const uint64_t*>(te + 0x38) == 0ULL) return false;
                uint8_t* src = fn_te_lock_read(const_cast<uint8_t*>(te));
                if (!src) return false;
                const bool ok = safe_memcpy_seh(dst, src, len);
                fn_te_unlock_read(const_cast<uint8_t*>(te));
                return ok;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // Fallback (or unit tests mocking TileHandle::Lock directly): pass `te + 0x38` with mode=1 (READ-ONLY!).
        if (tile_handle_slot && fn_tile_lock_ && fn_tile_unlock_) {
            __try {
                if (*reinterpret_cast<const uint64_t*>(tile_handle_slot) == 0ULL) return false;
                uint8_t* src = fn_tile_lock_(tile_handle_slot, 1);
                if (!src) return false;
                const bool ok = safe_memcpy_seh(dst, src, len);
                fn_tile_unlock_(tile_handle_slot);
                return ok;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
        return false;
    }

    void arm_timers_on_ui_thread(HWND mh, bool idle_only) noexcept {
        if (!mh || !IsWindow(mh)) return;
        if (!idle_only) {
            uint32_t deb = debounce_ms_.load(std::memory_order_relaxed);
            if (deb < 250u)   deb = 250u;
            if (deb > 10000u) deb = 10000u;
            SetTimer(mh, kTimerDebounce, deb, nullptr);
        }
        const uint32_t idle_sec = checkpoint_idle_sec_.load(std::memory_order_relaxed);
        if (idle_sec > 0u) {
            const uint32_t clamped = std::min<uint32_t>(idle_sec, 3600u);
            SetTimer(mh, kTimerIdleBackup, clamped * 1000u, nullptr);
        } else {
            KillTimer(mh, kTimerIdleBackup);
        }
    }

    static bool is_input_button_down(const AuxState* ax, bool include_rmb_mmb) noexcept {
        if (ax && ax->test_mode.load(std::memory_order_acquire)) {
            return ax->test_sim_pen_down.load(std::memory_order_relaxed);
        }
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return true;
        if (include_rmb_mmb) {
            if ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) return true;
            if ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) return true;
        }
        return false;
    }

    static bool is_csp_ui_busy_seh(AuxState* ax) noexcept {
        if (!ax) return false;
        __try {
            if (ax->fn_guard_popup && ax->fn_guard_popup() != 0) return true;
            if (ax->fn_guard_glock && ax->fn_guard_glock() != 0) return true;
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool dispatch_csp_recovery_save_seh(AuxState* ax) noexcept {
        if (!ax || !ax->fn_cmd_dispatch) return false;
        if (ax->evt_save_rec_imm == 0u) {
            ax->evt_save_rec_imm = register_save_recovery_imm_evt_seh(ax);
        }
        if (ax->evt_save_rec_imm == 0u) return false;
        __try {
            ax->fn_cmd_dispatch(ax->evt_save_rec_imm);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Every place that learns both a history's id and its file reports it here.
    static void remember_doc_path_locked(AuxState* ax, const std::string& doc_id, const std::wstring& path) {
        if (ax && history_util::path_matches_doc_id(doc_id, path)) ax->doc_paths[doc_id] = path;
    }

    // The one place that changes the drawing in front. Without a path of its own it takes the remembered one. If there is
    // none either, the path stays empty: never the one of the drawing that was in front before.
    void set_active_document_locked(AuxState* ax, std::string doc_id, std::wstring path = {}) {
        remember_doc_path_locked(ax, doc_id, path);
        if (!history_util::path_matches_doc_id(doc_id, path)) {
            path.clear();
            if (ax) {
                auto it = ax->doc_paths.find(doc_id);
                if (it != ax->doc_paths.end()) path = it->second;
            }
            if (path.empty() && doc_id == active_doc_.id()) path = active_doc_.path();
        }
        active_doc_.set(std::move(doc_id), std::move(path));
    }

    // Id and file of the drawing on screen. Looks at the layers first, because the file that was opened last is not
    // always the one being drawn on.
    void front_document_locked(AuxState* ax, std::string& out_doc_id, std::wstring& out_path) {
        if ((ax && !ax->pod_spans.empty()) || !offscreen_spans_.empty()) {
            int64_t cp = 0;
            resolve_matching_doc_id_locked(ax, out_doc_id, cp);
        }
        out_doc_id = active_doc_.id();
        out_path   = active_doc_.path();
    }

    // Higher means opened or saved later. 0: not in this session.
    static uint64_t opened_seq_locked(const AuxState* ax, const std::string& doc_id) {
        if (!ax) return 0ULL;
        auto it = ax->doc_opened_seq.find(doc_id);
        return (it != ax->doc_opened_seq.end()) ? it->second : 0ULL;
    }

    // Whose layers these are. `front_id` wins a tie, since a copy of a drawing has the same layer ids. Returns an empty
    // id when the layers of `front_id` are known and none of them is here: then it is a canvas without a history yet.
    std::string owner_of_layers_locked(
        const AuxState* ax, const std::vector<ClipLayerExternalMap>& layers, const std::string& front_id
    ) const {
        auto hits_in = [&](const std::unordered_map<std::string, std::pair<std::string, std::string>>& m) {
            size_t n = 0u;
            for (const auto& l : layers) if (m.find(l.layer_uuid_hex) != m.end()) ++n;
            return n;
        };
        if (layers.empty()) return front_id;
        const auto front = doc_layer_ext_map_.find(front_id);
        const bool front_known = (front != doc_layer_ext_map_.end() && !front->second.empty());
        std::string best = front_id;
        size_t best_hits = front_known ? hits_in(front->second) : 0u;
        for (const auto& kv : doc_layer_ext_map_) {
            const size_t h = hits_in(kv.second);
            if (h == 0u || h < best_hits) continue;
            if (h == best_hits && (best == front_id || opened_seq_locked(ax, kv.first) <= opened_seq_locked(ax, best))) continue;
            best_hits = h;
            best      = kv.first;
        }
        return (best_hits == 0u && front_known) ? std::string() : best;
    }

    // Zero-copy, O(1)-cached resolution of the matching (doc_id, cp_id) for offscreen_spans_.
    // Never allocates an unordered_set of all layer UUIDs and never copies doc_layer_ext_map_[best_doc]!
    // Also moves the pair of the drawing in front and the owner of a crash rescue file, so that all three agree.
    void resolve_matching_doc_id_locked(
        AuxState*    ax,
        std::string& out_doc_id,
        int64_t&     out_cp_id
    ) {
        out_doc_id.clear();
        out_cp_id = 0;
        if (doc_layer_ext_map_.empty()) {
            withdraw_emergency_doc_pod(ax);
            return;
        }

        const uint64_t cur_ep = ax ? ax->doc_map_epoch.load(std::memory_order_acquire) : 0ULL;
        if (ax && cur_ep != 0ULL && ax->cached_match_epoch == cur_ep &&
            !ax->cached_match_doc_id.empty() && ax->cached_match_cp_id > 0) {
            auto mit = doc_layer_ext_map_.find(ax->cached_match_doc_id);
            auto cit = doc_latest_cp_.find(ax->cached_match_doc_id);
            if (mit != doc_layer_ext_map_.end() && !mit->second.empty() &&
                cit != doc_latest_cp_.end() && cit->second > 0) {
                out_doc_id = ax->cached_match_doc_id;
                out_cp_id  = cit->second;
                if (active_doc_.id() != out_doc_id) set_active_document_locked(ax, out_doc_id);
                publish_emergency_doc_pod(ax, out_doc_id, out_cp_id);
                return;
            }
        }

        const bool use_pod = ax && !ax->pod_spans.empty();
        const size_t n_spans = use_pod ? ax->pod_spans.size() : offscreen_spans_.size();
        std::string key_buf(32u, '\0');
        auto count_matches_strided = [&](const std::unordered_map<std::string, std::pair<std::string, std::string>>& m, size_t step) -> size_t {
            if (m.empty() || n_spans == 0u) return 0u;
            size_t c = 0u;
            if (use_pod) {
                char hex[33]{};
                for (size_t i = 0u; i < n_spans; i += step) {
                    uuid16_to_ascii_hex_buf(ax->pod_spans[i].uuid16, hex);
                    std::memcpy(key_buf.data(), hex, 32u);
                    if (m.find(key_buf) != m.end()) ++c;
                }
            } else {
                for (size_t i = 0u; i < n_spans; i += step) {
                    const std::string& u = offscreen_spans_[i].layer_uuid_hex;
                    if (!u.empty() && m.find(u) != m.end()) ++c;
                }
            }
            return c;
        };

        // A copy of a drawing (Save As, a restored version) has the same layer ids, so the layers alone cannot tell the two
        // apart. The one opened or saved last wins then: after Save As, CSP keeps drawing in the new file.
        auto comparable = [&](const std::string& id) -> bool {
            auto mit = doc_layer_ext_map_.find(id);
            auto cit = doc_latest_cp_.find(id);
            return mit != doc_layer_ext_map_.end() && !mit->second.empty() && cit != doc_latest_cp_.end() && cit->second > 0;
        };
        auto pick_best = [&](size_t step, std::string& best_doc, size_t& best_hits) {
            best_doc.clear();
            best_hits = 0u;
            if (n_spans == 0u) {
                if (comparable(active_doc_.id())) best_doc = active_doc_.id();
                return;
            }
            for (const auto& kv : doc_layer_ext_map_) {
                if (kv.second.empty()) continue;
                auto cit = doc_latest_cp_.find(kv.first);
                if (cit == doc_latest_cp_.end() || cit->second <= 0) continue;
                const size_t h = count_matches_strided(kv.second, step);
                if (h == 0u || h < best_hits) continue;
                if (h == best_hits) {
                    const uint64_t a = opened_seq_locked(ax, kv.first), b = opened_seq_locked(ax, best_doc);
                    if (a < b || (a == b && kv.first != active_doc_.id())) continue;
                }
                best_hits = h;
                best_doc  = kv.first;
            }
        };

        // Fast strided sample (<= 64 probes per doc, 0 heap allocs); fall back to full scan only if 0 hits!
        const size_t sample_step = (n_spans > 64u) ? (n_spans / 64u) : 1u;
        std::string best_doc;
        size_t best_hits = 0u;
        pick_best(sample_step, best_doc, best_hits);
        if (best_hits == 0u && sample_step > 1u) {
            pick_best(1u, best_doc, best_hits);
        }

        if (!best_doc.empty()) {
            if (best_doc != active_doc_.id()) set_active_document_locked(ax, best_doc);
            out_doc_id = best_doc;
            out_cp_id  = doc_latest_cp_[best_doc];
            if (ax && cur_ep != 0ULL) {
                ax->cached_match_epoch  = cur_ep;
                ax->cached_match_doc_id = out_doc_id;
                ax->cached_match_cp_id  = out_cp_id;
            }
            if (ax) publish_emergency_doc_pod(ax, out_doc_id, out_cp_id);
        } else {
            withdraw_emergency_doc_pod(ax);
            // The layers of the drawing thought to be in front are known and none of them is on screen: this is a canvas
            // without a history yet. If they are not known, its first checkpoint may still be on the way.
            if (n_spans > 0u && comparable(active_doc_.id())) set_active_document_locked(ax, {});
        }
    }

    // Drain dirty tile ring on UI thread after pen lift (as soon as 1s!) -> micro-budgeted (<= 2ms)
    // raw-pixel snapshot with instant pen-down yield -> enqueue to low-I/O background WAL writer!
    // Guarantees 100% invisible backups: zero wait cursor, zero app freeze, zero input blocking.
    void flush_dirty_tiles_on_ui_thread() {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        auto ax = get_aux();
        restart_worker_if_due(ax.get());
        ax->diag_flush_in.fetch_add(1, std::memory_order_relaxed);

        // If mouse/pen button is currently down, defer WITHOUT draining dirty_ring_ so no stroke is ever dropped!
        if (is_input_button_down(ax.get(), false)) {
            ax->diag_yields.fetch_add(1, std::memory_order_relaxed);
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh) SetTimer(mh, kTimerDebounce, 250, nullptr);
            return;
        }

        LARGE_INTEGER qpc_freq{}, qpc_t0{};
        QueryPerformanceFrequency(&qpc_freq);
        QueryPerformanceCounter(&qpc_t0);
        auto elapsed_us = [&]() noexcept -> uint32_t {
            LARGE_INTEGER now_q{};
            QueryPerformanceCounter(&now_q);
            if (qpc_freq.QuadPart <= 0 || now_q.QuadPart <= qpc_t0.QuadPart) return 0u;
            return static_cast<uint32_t>(((now_q.QuadPart - qpc_t0.QuadPart) * 1000000LL) / qpc_freq.QuadPart);
        };
        auto record_flush_us = [&]() noexcept {
            const uint32_t us = elapsed_us();
            ax->diag_last_flush_us.store(us, std::memory_order_relaxed);
            uint32_t cur_max = ax->diag_max_flush_us.load(std::memory_order_relaxed);
            while (us > cur_max && !ax->diag_max_flush_us.compare_exchange_weak(cur_max, us, std::memory_order_relaxed)) {}
        };

        // Walk the full layer tree on structural edits, empty spans, or periodic idle metadata checks (>= 500 ms).
        bool need_idx = force_reindex_.exchange(false, std::memory_order_acq_rel);
        if (!need_idx) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            need_idx = ax->pod_spans.empty() && offscreen_spans_.empty();
        }
        if (!need_idx) {
            const uint64_t now_chk = GetTickCount64();
            const uint64_t last_ix = ax->last_index_ms.load(std::memory_order_relaxed);
            if (last_ix == 0ULL || (now_chk >= last_ix && (now_chk - last_ix) >= 500ULL)) {
                need_idx = true;
            }
        }
        if (need_idx) {
            try_index_active_canvas_on_ui_thread();
        }

        // Fast check whether we have a matching doc/checkpoint (O(1) cached, zero heap map copies!)
        std::string doc_id;
        int64_t cp_id = 0;
        bool has_spans = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            has_spans = !ax->pod_spans.empty() || !offscreen_spans_.empty();
            if (has_spans) {
                resolve_matching_doc_id_locked(ax.get(), doc_id, cp_id);
            }
        }

        // If a background checkpoint / LayerMap bootstrap is still finishing, defer WITHOUT draining dirty_ring_!
        if (doc_id.empty() || cp_id <= 0 || !has_spans) {
            if (ax->pending_cp_tasks.load(std::memory_order_acquire) > 0u &&
                ax->defer_retry_count.fetch_add(1, std::memory_order_relaxed) < 12u) {
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh) SetTimer(mh, kTimerDebounce, 300, nullptr);
                record_flush_us();
                return;
            }
            ax->defer_retry_count.store(0u, std::memory_order_relaxed);
            ax->diag_flush_nodoc.fetch_add(1, std::memory_order_relaxed);
            const uint32_t r0 = dirty_read_idx_.load(std::memory_order_relaxed);
            const uint32_t w0 = dirty_write_idx_.load(std::memory_order_acquire);
            if (r0 != w0) {
                uint32_t r = (w0 - r0 > kDirtyRingSize) ? (w0 - kDirtyRingSize) : r0;
                while (r != w0) {
                    dirty_ring_[r & (kDirtyRingSize - 1u)].store(nullptr, std::memory_order_relaxed);
                    ++r;
                }
                dirty_read_idx_.store(w0, std::memory_order_release);
                global_flush_epoch().fetch_add(1, std::memory_order_release);
            }
            ax->pending_dirty_tes.clear();
            record_flush_us();
            return;
        }
        ax->defer_retry_count.store(0u, std::memory_order_relaxed);

        // Drain unique dirty TileEntry* pointers into a compact sorted vector (zero hash-node allocs!)
        std::vector<uintptr_t> unique_tes;
        unique_tes.reserve(ax->pending_dirty_tes.size() + 64u);
        for (uintptr_t prev_te : ax->pending_dirty_tes) {
            if (prev_te) unique_tes.push_back(prev_te);
        }
        ax->pending_dirty_tes.clear();

        uint32_t r = dirty_read_idx_.load(std::memory_order_relaxed);
        const uint32_t w = dirty_write_idx_.load(std::memory_order_acquire);
        if (w - r > kDirtyRingSize) r = w - kDirtyRingSize;
        while (r != w) {
            void* p = dirty_ring_[r & (kDirtyRingSize - 1u)].exchange(nullptr, std::memory_order_acq_rel);
            if (p) unique_tes.push_back(reinterpret_cast<uintptr_t>(p));
            ++r;
        }
        dirty_read_idx_.store(w, std::memory_order_release);
        global_flush_epoch().fetch_add(1, std::memory_order_release);

        auto maybe_emit_tree_only_commit = [&]() -> bool {
            if (doc_id.empty() || cp_id <= 0) return false;
            uint64_t tree_tok = 0ULL;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                if (!ax->has_latest_tree || ax->latest_tree_blob.size() < 22u) return false;
                auto it = ax->last_committed_tree_hash_by_doc.find(doc_id);
                if (it != ax->last_committed_tree_hash_by_doc.end() && it->second == ax->latest_tree_hash) {
                    return false;
                }
                auto qit = ax->last_queued_tree_hash_by_doc.find(doc_id);
                if (qit != ax->last_queued_tree_hash_by_doc.end() && qit->second == ax->latest_tree_hash) {
                    return false;
                }
                tree_tok = ax->next_tree_tok++;
                ax->pending_trees_by_tok[tree_tok] = AuxState::PendingTreePayload{ ax->latest_tree_blob, ax->latest_tree_hash };
                ax->last_queued_tree_hash_by_doc[doc_id] = ax->latest_tree_hash;
            }
            ax->diag_tree_commits.fetch_add(1, std::memory_order_relaxed);
            BgTask task{};
            task.kind          = BgTask::Kind::WriteTileCommit;
            task.doc_id        = doc_id;
            task.checkpoint_id = cp_id;
            task.op_kind       = 14; // pure metadata / layer-tree commit
            task.is_structural = true;
            task.reason        = "|tr:" + std::to_string(tree_tok);
            if (!enqueue_bg_task(std::move(task))) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                ax->pending_trees_by_tok.erase(tree_tok);
                ax->last_queued_tree_hash_by_doc.erase(doc_id);
                ax->last_committed_tree_hash_by_doc.erase(doc_id);
                return false;
            }
            return true;
        };
        if (unique_tes.empty()) {
            if (!need_idx) {
                try_index_active_canvas_on_ui_thread();
            }
            if (maybe_emit_tree_only_commit()) {
                record_flush_us();
                return;
            }
            ax->diag_flush_empty.fetch_add(1, std::memory_order_relaxed);
            record_flush_us();
            return;
        }
        std::sort(unique_tes.begin(), unique_tes.end());
        unique_tes.erase(std::unique(unique_tes.begin(), unique_tes.end()), unique_tes.end());

        // Strict UI-thread invisibility budget: at most 48 tiles AND <= 2.0 ms per UI tick,
        // with instant yield if the user puts the stylus/mouse back down!
        static constexpr size_t   kMaxTilesPerUiSlice = 48u;
        static constexpr uint32_t kMaxUiSliceUs       = 2000u;

        struct ResolvedDirtyTile {
            uintptr_t   te_addr    = 0;
            std::string ext_id;
            uint32_t    tile_index = 0;
            uint32_t    tiles_x    = 0;
            uint32_t    tiles_y    = 0;
            int32_t     off_ox     = 0;
            int32_t     off_oy     = 0;
            bool        is_live    = false;
            uintptr_t   span_beg   = 0;
            uintptr_t   span_end   = 0;
        };
        std::vector<ResolvedDirtyTile> resolved_tiles;
        resolved_tiles.reserve(std::min<size_t>(unique_tes.size(), kMaxTilesPerUiSlice));
        bool any_mapped              = false;
        bool any_miss                = false;
        bool saw_unmapped_real_layer = false;
        bool yielded_early           = false;
        uint32_t miss_cnt            = 0u;

        // Resolve ONLY the dirty TileEntry* addresses in-place under state_mtx_ (zero copying of
        // the 2,000-element offscreen_spans_ vector or 2,000-entry doc_layer_ext_map_ hash map!).
        auto resolve_dirty_batch_locked = [&]() -> bool {
            resolved_tiles.clear();
            any_mapped = false;
            any_miss = false;
            saw_unmapped_real_layer = false;
            yielded_early = false;
            miss_cnt = 0u;
            ax->pending_dirty_tes.clear();

            resolve_matching_doc_id_locked(ax.get(), doc_id, cp_id);
            const bool use_pod = !ax->pod_spans.empty();
            if (doc_id.empty() || cp_id <= 0 || (!use_pod && offscreen_spans_.empty())) return false;
            auto mit = doc_layer_ext_map_.find(doc_id);
            if (mit == doc_layer_ext_map_.end() || mit->second.empty()) return false;
            const auto& uuid_to_ext = mit->second;

            auto base_grid_it = ax->doc_layer_base_grid.find(doc_id);
            auto resolve_span_tile = [&](uintptr_t te_addr, const std::string& uuid_hex, bool is_mask,
                                         uintptr_t sp_beg, uintptr_t sp_end, uint32_t sp_tx, uint32_t sp_ty,
                                         int32_t sp_ox, int32_t sp_oy) {
                const uint32_t tidx = static_cast<uint32_t>((te_addr - sp_beg) / 0x48u);
                uint32_t eff_tx = sp_tx;
                uint32_t eff_ty = sp_ty;
                const uint32_t span_tiles = static_cast<uint32_t>((sp_end - sp_beg) / 0x48u);
                if (eff_tx == 0u) eff_tx = std::max<uint32_t>(1u, span_tiles);
                if (eff_ty == 0u) eff_ty = (span_tiles + eff_tx - 1u) / eff_tx;

                auto ext_it = uuid_to_ext.find(uuid_hex);
                if (ext_it != uuid_to_ext.end()) {
                    const std::string& ext_id = is_mask ? ext_it->second.second : ext_it->second.first;
                    if (ext_id.size() == 40u) {
                        bool grid_changed = false;
                        if (base_grid_it != ax->doc_layer_base_grid.end()) {
                            auto git = base_grid_it->second.find(uuid_hex);
                            if (git != base_grid_it->second.end()) {
                                const auto& g = git->second;
                                if (is_mask) {
                                    grid_changed = (g.has_mask && g.m_tx > 0u && g.m_ty > 0u &&
                                                    (g.m_tx != eff_tx || g.m_ty != eff_ty || g.m_ox != sp_ox || g.m_oy != sp_oy));
                                } else {
                                    grid_changed = (g.has_render && g.r_tx > 0u && g.r_ty > 0u &&
                                                    (g.r_tx != eff_tx || g.r_ty != eff_ty || g.r_ox != sp_ox || g.r_oy != sp_oy));
                                }
                            }
                        }
                        if (!grid_changed) {
                            resolved_tiles.push_back(ResolvedDirtyTile{
                                te_addr, ext_id, tidx, eff_tx, eff_ty, sp_ox, sp_oy, false, sp_beg, sp_end
                            });
                            return;
                        }
                        // Existing layer resized/shifted origin vs base checkpoint: emit world-coordinate live: key
                        // so recovery rebases & rebuilds the full mip chain instead of shearing tile indices!
                        saw_unmapped_real_layer = true;
                        resolved_tiles.push_back(ResolvedDirtyTile{
                            te_addr,
                            make_live_layer_external_key(uuid_hex, is_mask, eff_tx, eff_ty, sp_ox, sp_oy, true),
                            tidx, eff_tx, eff_ty, sp_ox, sp_oy, true, sp_beg, sp_end
                        });
                        return;
                    }
                }
                // Newly created layer (or new layer mask) not yet present in base .clip checkpoint!
                // NEVER drop its strokes: journal under deterministic synthetic "live:<UUID>:<r|m>:<tx>x<ty>[@<ox>,<oy>]"
                // so commits & live previews record within 1s and .clip recovery synthesizes the layer cleanly!
                saw_unmapped_real_layer = true;
                resolved_tiles.push_back(ResolvedDirtyTile{
                    te_addr,
                    make_live_layer_external_key(uuid_hex, is_mask, eff_tx, eff_ty, sp_ox, sp_oy, sp_ox != 0 || sp_oy != 0),
                    tidx, eff_tx, eff_ty, sp_ox, sp_oy, true, sp_beg, sp_end
                });
            };

            std::string key_buf(32u, '\0');
            if (use_pod) {
                const auto& spans = ax->pod_spans;
                auto span_contains = [&](uintptr_t te_addr) -> const AuxState::PodOffscreenSpan* {
                    auto it = std::upper_bound(spans.begin(), spans.end(), te_addr,
                        [](uintptr_t val, const AuxState::PodOffscreenSpan& s) noexcept { return val < s.beg; });
                    if (it == spans.begin()) return nullptr;
                    --it;
                    if (te_addr < it->beg || te_addr >= it->end || ((te_addr - it->beg) % 0x48u) != 0) return nullptr;
                    return &(*it);
                };
                char hex[33]{};
                for (uintptr_t te_addr : unique_tes) {
                    const AuxState::PodOffscreenSpan* sp = span_contains(te_addr);
                    if (!sp) {
                        any_miss = true;
                        ++miss_cnt;
                        continue;
                    }
                    any_mapped = true;
                    if (resolved_tiles.size() >= kMaxTilesPerUiSlice) {
                        yielded_early = true;
                        ax->pending_dirty_tes.push_back(te_addr);
                        continue;
                    }
                    uuid16_to_ascii_hex_buf(sp->uuid16, hex);
                    std::memcpy(key_buf.data(), hex, 32u);
                    resolve_span_tile(te_addr, key_buf, sp->is_mask, sp->beg, sp->end, sp->tiles_x, sp->tiles_y, sp->off_ox, sp->off_oy);
                }
            } else {
                auto span_contains = [&](uintptr_t te_addr) -> const OffscreenSpan* {
                    auto it = std::upper_bound(offscreen_spans_.begin(), offscreen_spans_.end(), te_addr,
                        [](uintptr_t val, const OffscreenSpan& s) { return val < s.beg; });
                    if (it == offscreen_spans_.begin()) return nullptr;
                    --it;
                    if (te_addr < it->beg || te_addr >= it->end || ((te_addr - it->beg) % 0x48u) != 0) return nullptr;
                    return &(*it);
                };

                for (uintptr_t te_addr : unique_tes) {
                    const OffscreenSpan* sp = span_contains(te_addr);
                    if (!sp) {
                        any_miss = true;
                        ++miss_cnt;
                        continue;
                    }
                    any_mapped = true;
                    if (resolved_tiles.size() >= kMaxTilesPerUiSlice) {
                        yielded_early = true;
                        ax->pending_dirty_tes.push_back(te_addr);
                        continue;
                    }
                    resolve_span_tile(te_addr, sp->layer_uuid_hex, sp->is_mask, sp->beg, sp->end, sp->tiles_x, sp->tiles_y, 0, 0);
                }
            }
            return true;
        };

        bool batch_ok = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            batch_ok = resolve_dirty_batch_locked();
        }
        if (!batch_ok) {
            record_flush_us();
            return;
        }

        // Re-index on ANY span miss at most once every 5s (within 1ms budget headroom) so newly
        // created layers or reallocated TileEntry[] arrays are discovered even in mixed batches!
        if (any_miss && elapsed_us() < 1000u) {
            const uint64_t now_ms = GetTickCount64();
            const uint64_t prev_re = ax->last_miss_reindex_ms.load(std::memory_order_relaxed);
            if (now_ms - prev_re >= 250ULL) {
                ax->last_miss_reindex_ms.store(now_ms, std::memory_order_relaxed);
                if (try_index_active_canvas_on_ui_thread()) {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    if (!resolve_dirty_batch_locked()) {
                        record_flush_us();
                        return;
                    }
                }
            }
        }
        if (miss_cnt > 0u) {
            ax->diag_flush_miss_te.fetch_add(miss_cnt, std::memory_order_relaxed);
        }

        // One-time micro-seeded capture of any pre-existing non-empty tiles on newly discovered
        // unmapped layers (queued into pending_dirty_tes -> strictly respects 48-tile / 2ms slices!).
        if (saw_unmapped_real_layer && !resolved_tiles.empty()) {
            if (ax->seeded_live_layers.size() > 8192u) ax->seeded_live_layers.clear();
            std::vector<uintptr_t> seed_buf(4096u, 0u);
            for (const auto& rt : resolved_tiles) {
                if (!rt.is_live || rt.span_beg == 0 || rt.span_end <= rt.span_beg) continue;
                LiveLayerExternalKey slk{};
                const std::string stag_key = parse_live_layer_external_key(rt.ext_id, slk)
                    ? (slk.uuid_hex + (slk.is_mask ? ":m" : ":r"))
                    : rt.ext_id;
                const std::string stag = doc_id + "|" + std::to_string(cp_id) + "|" + stag_key +
                    "|" + std::to_string(rt.tiles_x) + "x" + std::to_string(rt.tiles_y) +
                    "@" + std::to_string(rt.off_ox) + "," + std::to_string(rt.off_oy);
                if (ax->seeded_live_layers.insert(stag).second) {
                    size_t scnt = 0u;
                    collect_nonempty_span_tiles_seh(rt.span_beg, rt.span_end, seed_buf.data(), seed_buf.size(), scnt);
                    for (size_t si = 0u; si < scnt; ++si) {
                        const uintptr_t ste = seed_buf[si];
                        if (!std::binary_search(unique_tes.begin(), unique_tes.end(), ste)) {
                            ax->pending_dirty_tes.push_back(ste);
                            yielded_early = true;
                        }
                    }
                }
            }
        }

        std::vector<JournalTileInput> snap_tiles;
        snap_tiles.reserve(resolved_tiles.size());
        struct DirtyTileCoord { int32_t cx0, cy0, cx1, cy1; };
        std::vector<DirtyTileCoord> dirty_canvas_boxes;
        dirty_canvas_boxes.reserve(resolved_tiles.size());

        bool copy_yielded = false;
        for (size_t idx = 0u; idx < resolved_tiles.size(); ++idx) {
            const auto& rt = resolved_tiles[idx];
            if (copy_yielded) {
                ax->pending_dirty_tes.push_back(rt.te_addr);
                continue;
            }
            if (idx > 0u) {
                if (((idx & 3u) == 0u && is_input_button_down(ax.get(), false)) ||
                    elapsed_us() >= kMaxUiSliceUs) {
                    copy_yielded  = true;
                    yielded_early = true;
                    ax->diag_yields.fetch_add(1, std::memory_order_relaxed);
                    ax->pending_dirty_tes.push_back(rt.te_addr);
                    continue;
                }
            }

            const auto* te_ptr = reinterpret_cast<const uint8_t*>(rt.te_addr);
            RawTileSnapshotPod hdr{};
            if (!read_tile_header_pod_seh(te_ptr, hdr)) continue;

            JournalTileInput jti{};
            jti.external_id = rt.ext_id;
            jti.tile_index  = rt.tile_index;
            jti.width       = hdr.width;
            jti.height      = hdr.height;
            jti.raw_len     = hdr.raw_len;
            jti.is_empty    = hdr.is_empty;

            if (!hdr.is_empty && hdr.raw_len > 0) {
                jti.raw_pixels.resize(hdr.raw_len);
                if (!copy_tile_pixels_from_te_seh(
                        te_ptr, hdr.handle, jti.raw_pixels.data(), hdr.raw_len,
                        ax->fn_te_lock_read, ax->fn_te_unlock_read)) {
                    ax->diag_tile_copy_fail.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            if (rt.tiles_x > 0u && hdr.width > 0u && hdr.height > 0u) {
                const int32_t dtx = static_cast<int32_t>(jti.tile_index % rt.tiles_x);
                const int32_t dty = static_cast<int32_t>(jti.tile_index / rt.tiles_x);
                dirty_canvas_boxes.push_back(DirtyTileCoord{
                    dtx * static_cast<int32_t>(hdr.width),
                    dty * static_cast<int32_t>(hdr.height),
                    (dtx + 1) * static_cast<int32_t>(hdr.width),
                    (dty + 1) * static_cast<int32_t>(hdr.height)
                });
            }
            if (rt.is_live) {
                ax->diag_flush_live_tiles.fetch_add(1, std::memory_order_relaxed);
            }
            snap_tiles.push_back(std::move(jti));
        }

        if (yielded_early && !ax->pending_dirty_tes.empty()) {
            if (!copy_yielded) {
                ax->diag_yields.fetch_add(1, std::memory_order_relaxed);
            }
            // Schedule tiny continuation slice (or wait 250ms if pen went back down)
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh && IsWindow(mh)) {
                const UINT delay = is_input_button_down(ax.get(), false) ? 250u : 32u;
                SetTimer(mh, kTimerDebounce, delay, nullptr);
            }
        }

        if (saw_unmapped_real_layer) {
            structural_dirty_.store(true, std::memory_order_relaxed);
        }

        if (snap_tiles.empty()) {
            if (!maybe_emit_tree_only_commit()) {
                ax->diag_flush_nomap.fetch_add(1, std::memory_order_relaxed);
            }
            record_flush_us();
            return;
        }

        // Capture incremental live canvas thumbnail strictly within remaining <= 2.0 ms UI micro-budget!
        // Reads ONLY changed clean composited tiles (typically 1..16 tiles, ~0.05..0.35 ms) from
        // CanvasMipChain; PNG compression runs 100% off-thread on the low-priority BG worker.
        std::string preview_token;
        const uint8_t* cur_root = ax->last_indexed_root.load(std::memory_order_acquire);
        std::vector<int32_t> dirty_boxes_flat;
        dirty_boxes_flat.reserve(dirty_canvas_boxes.size() * 4u);
        for (const auto& b : dirty_canvas_boxes) {
            dirty_boxes_flat.push_back(b.cx0);
            dirty_boxes_flat.push_back(b.cy0);
            dirty_boxes_flat.push_back(b.cx1);
            dirty_boxes_flat.push_back(b.cy1);
        }
        const uint32_t used_so_far_us = elapsed_us();
        if (!yielded_early && used_so_far_us + 200u < kMaxUiSliceUs && !is_input_button_down(ax.get(), false)) {
            const uint32_t pv_budget_us = std::min<uint32_t>(1500u, kMaxUiSliceUs - used_so_far_us);
            PendingPreviewFrame pf{};
            if (capture_live_preview_frame_on_ui_thread(ax.get(), cur_root, doc_id, dirty_boxes_flat, pf, pv_budget_us)) {
                const uint64_t tok = ax->next_prev_token.fetch_add(1, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> plk(ax->prev_mtx);
                    if (ax->pending_previews.size() > 32u) {
                        ax->pending_previews.erase(ax->pending_previews.begin());
                    }
                    ax->pending_previews[tok] = std::move(pf);
                }
                preview_token = "pv:" + std::to_string(tok);
            }
        }
        if (!preview_token.empty()) {
            // WriteTileCommit backfills earlier preview-less slices in this same (doc_id, cp_id) burst;
            // only clear deferred_preview if it belongs to this same document & checkpoint!
            if (ax->deferred_preview.active &&
                ax->deferred_preview.doc_id == doc_id &&
                ax->deferred_preview.checkpoint_id == cp_id) {
                ax->deferred_preview.active = false;
                ax->deferred_preview.dirty_boxes_flat.clear();
                if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
                    KillTimer(mh, kTimerDeferredPreview);
                }
            }
        } else if (cur_root && !doc_id.empty()) {
            // Slice hit budget, yielded mid-burst, or pen went back down: schedule a deferred
            // preview-only micro-slice so ALL commits in this burst receive a complete full-canvas thumbnail!
            auto& dp = ax->deferred_preview;
            if (!dp.active || dp.doc_id != doc_id || dp.checkpoint_id != cp_id || dp.root_layer != cur_root) {
                dp.dirty_boxes_flat = dirty_boxes_flat;
            } else if (dp.dirty_boxes_flat.size() < 256u) {
                dp.dirty_boxes_flat.insert(dp.dirty_boxes_flat.end(), dirty_boxes_flat.begin(), dirty_boxes_flat.end());
            }
            dp.active        = true;
            dp.retries       = 0u;
            dp.defer_waits   = 0u;
            dp.doc_id        = doc_id;
            dp.checkpoint_id = cp_id;
            dp.root_layer    = cur_root;
            if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
                SetTimer(mh, kTimerDeferredPreview, yielded_early ? 80u : 48u, nullptr);
            }
        }
        record_flush_us();

        ax->diag_flush_enq.fetch_add(1, std::memory_order_relaxed);

        BgTask task{};
        task.kind          = BgTask::Kind::WriteTileCommit;
        task.doc_id        = doc_id;
        task.checkpoint_id = cp_id;
        task.op_kind       = pending_op_kind_.load(std::memory_order_relaxed);
        task.is_structural = structural_dirty_.load(std::memory_order_relaxed);
        task.reason        = std::move(preview_token);
        task.tiles         = std::move(snap_tiles);
        uint64_t tree_tok = 0ULL;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (ax->has_latest_tree && ax->latest_tree_blob.size() >= 22u) {
                auto it = ax->last_committed_tree_hash_by_doc.find(doc_id);
                auto qit = ax->last_queued_tree_hash_by_doc.find(doc_id);
                const bool same_comm = (it != ax->last_committed_tree_hash_by_doc.end() && it->second == ax->latest_tree_hash);
                const bool same_q    = (qit != ax->last_queued_tree_hash_by_doc.end() && qit->second == ax->latest_tree_hash);
                if (!same_comm && !same_q) {
                    tree_tok = ax->next_tree_tok++;
                    ax->pending_trees_by_tok[tree_tok] = AuxState::PendingTreePayload{ ax->latest_tree_blob, ax->latest_tree_hash };
                    ax->last_queued_tree_hash_by_doc[doc_id] = ax->latest_tree_hash;
                    ax->diag_tree_commits.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (tree_tok != 0ULL) {
            task.reason += "|tr:" + std::to_string(tree_tok);
        }
        if (!enqueue_bg_task(std::move(task))) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (tree_tok != 0ULL) {
                ax->pending_trees_by_tok.erase(tree_tok);
                ax->last_queued_tree_hash_by_doc.erase(doc_id);
            }
            ax->last_committed_tree_hash_by_doc.erase(doc_id);
        }
    }

    void flush_deferred_preview_on_ui_thread() {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        auto ax = get_aux();
        auto& dp = ax->deferred_preview;
        if (!dp.active || !dp.root_layer || dp.doc_id.empty()) {
            dp.active = false;
            return;
        }
        if (is_input_button_down(ax.get(), false)) {
            if (++dp.retries <= 6u) {
                if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
                    SetTimer(mh, kTimerDeferredPreview, 120u, nullptr);
                }
            } else {
                dp.active = false;
                dp.dirty_boxes_flat.clear();
            }
            return;
        }
        PendingPreviewFrame pf{};
        ax->last_prev_defer_ms = 0u;
        const bool ok = capture_live_preview_frame_on_ui_thread(
            ax.get(), dp.root_layer, dp.doc_id, dp.dirty_boxes_flat, pf, 1800u);
        if (!ok) {
            const uint32_t defer_ms = ax->last_prev_defer_ms;
            if (defer_ms > 0u && ++dp.defer_waits <= 6u) {
                if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
                    SetTimer(mh, kTimerDeferredPreview, std::clamp(defer_ms, 80u, 1600u), nullptr);
                }
            } else if (++dp.retries <= 3u) {
                if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
                    SetTimer(mh, kTimerDeferredPreview, 150u, nullptr);
                }
            } else {
                dp.active = false;
                dp.dirty_boxes_flat.clear();
            }
            return;
        }
        const uint64_t tok = ax->next_prev_token.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> plk(ax->prev_mtx);
            if (ax->pending_previews.size() > 32u) {
                ax->pending_previews.erase(ax->pending_previews.begin());
            }
            ax->pending_previews[tok] = std::move(pf);
        }
        BgTask task{};
        task.kind          = BgTask::Kind::AttachCommitPreview;
        task.doc_id        = dp.doc_id;
        task.checkpoint_id = dp.checkpoint_id;
        task.reason        = "pv:" + std::to_string(tok);
        dp.active = false;
        dp.dirty_boxes_flat.clear();
        enqueue_bg_task(std::move(task));
    }

    // Idle-Backup Timer Handler (fires at `history_checkpoint_idle_sec` after edits):
    // 100% INVISIBLE & NON-BLOCKING: NEVER calls CSP's synchronous `filesaveasrecoveryimmediately`
    // (which causes busy cursor + app freeze + input block!). Instead:
    //   1) Flushes any pending dirty tiles within our <= 2ms UI micro-budget,
    //   2) Enqueues a 100% off-thread background .clip compaction (`CompactCheckpoint`) once
    //      enough WAL commits accumulate (>= 25 commits or >= 3 min since last checkpoint).
    void on_idle_backup_timer_on_ui_thread() {
        if (!is_ready() || !enabled_.load(std::memory_order_relaxed)) return;
        const uint32_t idle_sec = checkpoint_idle_sec_.load(std::memory_order_relaxed);
        if (idle_sec == 0u) return;

        auto ax = get_aux();
        ax->diag_idle_fire.fetch_add(1, std::memory_order_relaxed);
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);

        // Defer cleanly while pen/mouse is pressed or CSP has an active popup/modal dialog
        const bool pen_or_btn_down = is_input_button_down(ax.get(), true);
        if (pen_or_btn_down || is_csp_ui_busy_seh(ax.get())) {
            ax->diag_idle_busy.fetch_add(1, std::memory_order_relaxed);
            if (mh && IsWindow(mh)) SetTimer(mh, kTimerIdleBackup, 1000, nullptr);
            return;
        }

        const uint64_t last_ed = last_edit_tick_.load(std::memory_order_relaxed);
        if (last_ed == 0ULL) return;
        const uint64_t now     = GetTickCount64();
        const uint64_t idle_ms = static_cast<uint64_t>(idle_sec) * 1000ULL;
        if (now < last_ed || (now - last_ed) < idle_ms) {
            const uint64_t rem = (now < last_ed) ? idle_ms : (idle_ms - (now - last_ed));
            if (mh && IsWindow(mh)) {
                SetTimer(mh, kTimerIdleBackup, static_cast<UINT>(std::max<uint64_t>(250ULL, rem)), nullptr);
            }
            return;
        }

        // Re-index active canvas (captures pure renames/reorders/folder/metadata edits) & flush dirty tiles
        try_index_active_canvas_on_ui_thread();
        flush_dirty_tiles_on_ui_thread();

        // If a background checkpoint/compaction/bootstrap task is already running, skip duplicating
        if (ax->pending_cp_tasks.load(std::memory_order_acquire) > 0u) {
            if (mh && IsWindow(mh)) SetTimer(mh, kTimerIdleBackup, 1000, nullptr);
            return;
        }

        const uint32_t c_since = ax->commits_since_cp.load(std::memory_order_relaxed);
        const uint64_t last_cp = ax->last_cp_completed_ms.load(std::memory_order_relaxed);
        const bool need_bg_compact =
            (c_since >= 25u) ||
            (c_since > 0u && (last_cp == 0ULL || (now - last_cp) >= 180000ULL));
        if (!need_bg_compact) {
            ax->diag_idle_noneed.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // Fire at most once per edit tick & respect idle cooldown (zero I/O spam!)
        if (ax->last_idle_trigger_edit_tick.load(std::memory_order_relaxed) == last_ed) return;
        const uint64_t last_trig = ax->last_idle_trigger_ms.load(std::memory_order_relaxed);
        if (last_trig > 0ULL && now >= last_trig && (now - last_trig) < std::max<uint64_t>(idle_ms, 30000ULL)) {
            return;
        }

        if (ax->idle_dispatching.exchange(true, std::memory_order_acq_rel)) return;
        ax->last_idle_trigger_edit_tick.store(last_ed, std::memory_order_release);
        ax->last_idle_trigger_ms.store(now, std::memory_order_release);

        if (ax->test_idle_cb) {
            ax->test_idle_cb(ax->test_idle_ctx);
        } else {
            // Enqueue 100% background off-thread compaction (zero CSP UI calls, zero cursor/freeze!)
            std::string  doc_id;
            std::wstring orig_path;
            int64_t      base_cp = 0;
            int64_t      latest_cid = 0;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                front_document_locked(ax.get(), doc_id, orig_path);
                auto cit  = doc_latest_cp_.find(doc_id);
                if (cit != doc_latest_cp_.end()) base_cp = cit->second;
                auto lit  = ax->last_commit_id_by_doc.find(doc_id);
                if (lit != ax->last_commit_id_by_doc.end()) latest_cid = lit->second;
            }
            if (!doc_id.empty() && base_cp > 0 && latest_cid > 0) {
                BgTask task{};
                task.kind          = BgTask::Kind::CompactCheckpoint;
                task.doc_id        = std::move(doc_id);
                task.original_path = std::move(orig_path);
                task.checkpoint_id = base_cp;
                task.reason        = "bg_compact";
                enqueue_bg_task(std::move(task));
            }
        }
        ax->idle_dispatching.store(false, std::memory_order_release);
    }

    // Background worker thread (THREAD_MODE_BACKGROUND_BEGIN: very low CPU + disk I/O + memory priority):
    // 100% invisible to Clip Studio Paint drawing, canvas rendering, and swap I/O!
    bool enqueue_bg_task(BgTask&& t) {
        const bool is_cp_or_map =
            (t.kind == BgTask::Kind::SnapshotCheckpoint ||
             t.kind == BgTask::Kind::CompactCheckpoint  ||
             t.kind == BgTask::Kind::LoadLayerMap);
        bool pushed = false;
        {
            std::lock_guard<std::mutex> lk(bg_mtx_);
            if (bg_queue_.size() <= 64) {
                bg_queue_.push_back(std::move(t));
                pushed = true;
            }
        }
        if (pushed) {
            if (is_cp_or_map) {
                get_aux()->pending_cp_tasks.fetch_add(1, std::memory_order_acq_rel);
            }
            if (wake_event_) SetEvent(wake_event_);
            if (auto ax = try_get_aux()) restart_worker_if_due(ax.get());
        }
        return pushed;
    }

    void enqueue_layer_map_bootstrap() {
        // After the layer maps, so that the first strokes of the session do not wait for the repair.
        for (const auto kind : { BgTask::Kind::LoadLayerMap, BgTask::Kind::RepairIdentities }) {
            {
                std::lock_guard<std::mutex> lk(bg_mtx_);
                bool queued = false; // handed over by the previous worker
                for (const auto& q : bg_queue_) queued = queued || q.kind == kind;
                if (queued) continue;
            }
            BgTask t{};
            t.kind = kind;
            enqueue_bg_task(std::move(t));
        }
    }

    // Stops the worker and starts one that runs this version's code. A task that cannot be interrupted, such as a large
    // compaction, may take longer than `wait_ms`. Then the new worker starts as soon as the old one is gone: a session
    // without a worker would lose every later edit.
    bool restart_worker(DWORD wait_ms) {
        auto ax = get_aux();
        std::lock_guard<std::mutex> lk(ax->worker_mtx);
        if (worker_thread_) {
            stop_worker_.store(true, std::memory_order_release);
            if (wake_event_) SetEvent(wake_event_);
            if (WaitForSingleObject(worker_thread_, wait_ms) != WAIT_OBJECT_0) {
                if (!ax->worker_restart_due.exchange(true, std::memory_order_acq_rel)) {
                    bug_report::record_event(bug_report::EvtSrc::Diag, "History worker still busy: the new one starts when it is done");
                }
                // The next edit or task may not come for a while, and the queue can already hold handed over work.
                const HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && GetWindowThreadProcessId(mh, nullptr) == GetCurrentThreadId()) {
                    SetTimer(mh, kTimerWorkerRestart, 250u, nullptr);
                }
                return false;
            }
            CloseHandle(worker_thread_);
            worker_thread_ = nullptr;
        }
        ax->worker_restart_due.store(false, std::memory_order_release);
        if (!wake_event_) wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        {
            // Strokes wait for checkpoints that are still queued, and this version has not counted the handed over ones.
            std::lock_guard<std::mutex> qlk(bg_mtx_);
            uint32_t n = 0u;
            for (const auto& q : bg_queue_) {
                if (q.kind == BgTask::Kind::SnapshotCheckpoint || q.kind == BgTask::Kind::CompactCheckpoint ||
                    q.kind == BgTask::Kind::LoadLayerMap) ++n;
            }
            ax->pending_cp_tasks.store(n, std::memory_order_release);
        }
        stop_worker_.store(false, std::memory_order_release);
        worker_thread_ = CreateThread(nullptr, 0, &RunningFileHistoryEngine::worker_proc, this, 0, nullptr);
        if (wake_event_) SetEvent(wake_event_);
        return worker_thread_ != nullptr;
    }

    // Never waits, so any thread may call it.
    void restart_worker_if_due(AuxState* ax) {
        if (ax && ax->worker_restart_due.load(std::memory_order_acquire)) restart_worker(0u);
    }

    static DWORD WINAPI worker_proc(LPVOID param) {
        // Use BELOW_NORMAL rather than THREAD_MODE_BACKGROUND_BEGIN (IoPriorityVeryLow + IDLE)
        // so background SQLite WAL commits/checkpoints never suffer multi-second priority-inversion
        // starvation under disk activity while still yielding CPU to CSP's UI and canvas workers.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        auto* self = reinterpret_cast<RunningFileHistoryEngine*>(param);
        self->worker_loop();
        return 0;
    }

    void worker_loop() {
        uint64_t last_prune_ms = GetTickCount64();
        uint64_t last_hb_ms    = GetTickCount64();
        uint64_t last_wal_ms   = GetTickCount64();

        while (!stop_worker_.load(std::memory_order_acquire)) {
            if (wake_event_) WaitForSingleObject(wake_event_, 5000);

            while (!stop_worker_.load(std::memory_order_acquire)) {
                BgTask task{};
                auto ax = try_get_aux();
                {
                    std::lock_guard<std::mutex> lk(bg_mtx_);
                    if (bg_queue_.empty()) break;
                    task = std::move(bg_queue_.front());
                    bg_queue_.pop_front();
                    // Set under the queue lock: otherwise a waiter can see an empty queue and an idle worker
                    // while this task has not started yet.
                    if (ax) ax->bg_executing.store(true, std::memory_order_release);
                }
                if (!run_bg_task(ax.get(), task, false)) {
                    std::lock_guard<std::mutex> lk(bg_mtx_);
                    bg_queue_.push_front(std::move(task));
                }
                if (ax) ax->bg_executing.store(false, std::memory_order_release);
            }
            if (stop_worker_.load(std::memory_order_acquire)) break;

            const uint64_t now = GetTickCount64();
            if (now - last_hb_ms >= 30000ULL) {
                store_.touch_heartbeat();
                last_hb_ms = now;
            }
            if (now - last_wal_ms >= 60000ULL) {
                store_.try_checkpoint_wal_passive_nonblocking();
                last_wal_ms = now;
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
        finish_queue_before_stop();
    }

    // False when the task gave way to a stop and has to be run again.
    bool run_bg_task(AuxState* ax, const BgTask& task, bool must_finish) {
        if (ax) { ax->bg_interrupted = false; ax->bg_must_finish = must_finish; }
        process_bg_task(task);
        return !(ax && ax->bg_interrupted);
    }

    // Edits are written before the worker stops: their layer tree and preview live in this version of the DLL, so nobody
    // else can write them. Everything else is complete in itself, goes back into the queue in the same order and is run by
    // the next worker. The exception is a checkpoint with edits of the same drawing behind it. An edit is stored on top of
    // the newest checkpoint, so written first it would be missing from everything that builds on that checkpoint.
    void finish_queue_before_stop() {
        auto ax = try_get_aux();
        if (!ax) return;
        std::deque<BgTask> mine, later;
        {
            std::lock_guard<std::mutex> lk(bg_mtx_);
            mine.swap(bg_queue_);
            ax->bg_executing.store(true, std::memory_order_release);
        }
        bool hand_over_rest = false;
        while (!mine.empty()) {
            BgTask t = std::move(mine.front());
            mine.pop_front();
            bool run_now = false;
            if (!hand_over_rest) {
                if (t.kind == BgTask::Kind::WriteTileCommit || t.kind == BgTask::Kind::AttachCommitPreview) {
                    // After a slow stop the queue can hold edits of the next version. They stay together, in order.
                    run_now = has_own_payloads(ax.get(), t);
                    hand_over_rest = !run_now;
                } else if (t.kind == BgTask::Kind::SnapshotCheckpoint && !ax->shutting_down.load(std::memory_order_acquire)) {
                    for (const auto& n : mine) {
                        run_now = run_now || (n.kind == BgTask::Kind::WriteTileCommit &&
                                              (n.doc_id == t.doc_id || t.reason == "idle_structural"));
                    }
                }
            }
            if (!run_now || !run_bg_task(ax.get(), t, true)) later.push_back(std::move(t));
        }
        std::lock_guard<std::mutex> lk(bg_mtx_);
        bg_queue_.insert(bg_queue_.begin(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
        ax->bg_executing.store(false, std::memory_order_release);
    }

    bool has_own_payloads(AuxState* ax, const BgTask& t) {
        if (t.reason.compare(0, 3, "pv:") == 0) {
            const uint64_t tok = std::strtoull(t.reason.c_str() + 3, nullptr, 10);
            if (tok < ax->token_base || tok >= ax->next_prev_token.load(std::memory_order_acquire)) return false;
        }
        const size_t tr = t.reason.find("|tr:");
        if (tr != std::string::npos) {
            const uint64_t tok = std::strtoull(t.reason.c_str() + tr + 4u, nullptr, 10);
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (tok < ax->token_base || tok >= ax->next_tree_tok) return false;
        }
        return true;
    }

    // Asked at the points where a task can be given up without leaving anything half done.
    bool give_way_to_stop(AuxState* ax) const noexcept {
        if (!stop_worker_.load(std::memory_order_acquire) || ax->bg_must_finish) return false;
        ax->bg_interrupted = true;
        return true;
    }

    static bool copy_file_with_retry(const std::wstring& src, const std::wstring& dst) noexcept {
        static constexpr DWORD kDelaysMs[3] = { 0u, 60u, 180u };
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (kDelaysMs[attempt] > 0u) Sleep(kDelaysMs[attempt]);
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE) != 0) return true;
            const DWORD err = GetLastError();
            if (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        }
        return false;
    }

    void verify_and_release_atomic_guard(const std::wstring& source_clip, const std::wstring& guard_path) noexcept {
        if (guard_path.empty()) return;
        if (FatalCrashLatch::is_fatal_crash_cross_gen()) return;
        if (source_clip.empty() || GetFileAttributesW(source_clip.c_str()) == INVALID_FILE_ATTRIBUTES) {
            bug_report::record_event(bug_report::EvtSrc::Diag, "Atomic guard preserved: saved clip missing");
            return;
        }
        std::string verr;
        if (verify_clip_file(source_clip, verr, true, false /* don't hold guard solely for legacy dup MainIds */)) {
            if (!FatalCrashLatch::is_fatal_crash_cross_gen()) {
                DeleteFileW(guard_path.c_str());
            }
        } else {
            bug_report::record_event(bug_report::EvtSrc::Diag, "Atomic guard preserved: verify_clip_file failed: %s", verr.c_str());
        }
    }

    // Once per start: gives histories that an older version filed under another drawing's name their own name back.
    void repair_document_identities_bg(AuxState* ax) {
        static constexpr uint64_t kMaxMs = 1500ULL; // edits wait in the queue meanwhile
        const uint64_t t0 = GetTickCount64();
        const HistoryIdentityRepair r = store_.repair_document_identities(
            [](const std::wstring& clip, std::wstring& out_file, std::wstring& out_canvas) {
                ClipMetadata meta{};
                if (!extract_clip_metadata(clip, meta) || !meta.has_recovery_info) return false;
                out_file   = meta.recovery_file_path;
                out_canvas = meta.recovery_canvas_name;
                return true;
            },
            [&]() { return !give_way_to_stop(ax) && (GetTickCount64() - t0) < kMaxMs; });
        if (!r.found.empty()) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            for (const auto& f : r.found) remember_doc_path_locked(ax, f.first, f.second);
            if (active_doc_.path().empty()) set_active_document_locked(ax, active_doc_.id());
        }
        if (r.changed && ax) ax->store_mutation_seq.fetch_add(1, std::memory_order_release);
        if (r.wrong > 0u || r.unknown > 0u) {
            bug_report::record_event(
                bug_report::EvtSrc::Diag,
                "History names checked: wrong=%u from_rows=%u from_backups=%u unknown=%u time_up=%d ms=%llu",
                r.wrong, r.from_rows, r.from_recovery, r.unknown, r.out_of_time ? 1 : 0,
                static_cast<unsigned long long>(GetTickCount64() - t0));
        }
    }

    void process_bg_task(const BgTask& task) {
        auto ax = get_aux();
        struct PendingDecGuard {
            std::shared_ptr<AuxState> a;
            bool active = false;
            ~PendingDecGuard() {
                if (active && a && !a->bg_interrupted) { // an interrupted task goes back into the queue
                    uint32_t cur = a->pending_cp_tasks.load(std::memory_order_acquire);
                    while (cur > 0u && !a->pending_cp_tasks.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel)) {}
                }
            }
        } dec_guard{ ax, (task.kind == BgTask::Kind::SnapshotCheckpoint || task.kind == BgTask::Kind::CompactCheckpoint || task.kind == BgTask::Kind::LoadLayerMap) };

        if (task.kind == BgTask::Kind::LoadLayerMap) {
            // Populate doc_layer_ext_map_ & doc_latest_cp_ from existing checkpoints in history.db
            // (crucial after hot-reload or when reopening CSP with existing tracked documents!).
            auto docs = store_.list_documents();
            std::string cur_active;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                // Every known file, not only those whose layers are loaded below.
                for (const auto& d : docs) remember_doc_path_locked(ax.get(), d.doc_id, d.file_path);
                cur_active = active_doc_.id();
                if (active_doc_.path().empty()) set_active_document_locked(ax.get(), cur_active);
            }
            const size_t max_docs = std::min<size_t>(docs.size(), 8u);
            std::vector<HistoryDocSummary> targets;
            targets.reserve(max_docs + 1u);
            bool active_added = false;
            for (size_t i = 0; i < max_docs; ++i) {
                if (docs[i].doc_id == cur_active) active_added = true;
                targets.push_back(docs[i]);
            }
            if (!cur_active.empty() && !active_added) {
                for (size_t i = max_docs; i < docs.size(); ++i) {
                    if (docs[i].doc_id == cur_active) {
                        targets.push_back(docs[i]);
                        break;
                    }
                }
            }

            for (const auto& d : targets) {
                if (give_way_to_stop(ax.get())) break;
                bool have_map = false;
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    auto mit = doc_layer_ext_map_.find(d.doc_id);
                    auto cit = doc_latest_cp_.find(d.doc_id);
                    have_map = (mit != doc_layer_ext_map_.end() && !mit->second.empty() &&
                                cit != doc_latest_cp_.end() && cit->second > 0);
                }
                bool have_base_preview = false;
                {
                    std::lock_guard<std::mutex> plk(ax->prev_mtx);
                    have_base_preview = (ax->doc_base_previews.find(d.doc_id) != ax->doc_base_previews.end());
                }
                if (have_map && have_base_preview) {
                    continue;
                }
                const auto snaps = store_.list_timeline_for_document(d.doc_id, 40);
                const bool is_unsaved_doc = history_util::is_unsaved_canvas_path(d.file_path);
                std::wstring best_stock_preview_cp;
                std::wstring fallback_preview_cp;
                for (const auto& s : snaps) {
                    if (!s.is_checkpoint || s.checkpoint_id <= 0) continue;
                    const std::wstring cp_path = store_.get_checkpoint_file_path(s.checkpoint_id);
                    if (cp_path.empty() || GetFileAttributesW(cp_path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                    ClipMetadata meta{};
                    if (!extract_clip_metadata(cp_path, meta) || meta.layers.empty()) continue;

                    // Skip backups that were filed under the wrong drawing. The id decides, not the stored path: that one
                    // can be missing, and then good backups would be skipped.
                    if (meta.has_recovery_info) {
                        if (!meta.recovery_file_path.empty()) {
                            if (history_util::doc_id_from_path(meta.recovery_file_path) != d.doc_id) continue;
                        } else if (!d.file_path.empty() && !is_unsaved_doc) {
                            continue;
                        }
                    }

                    if (!have_map) {
                        std::unordered_map<std::string, std::pair<std::string, std::string>> m;
                        for (auto& r : meta.layers) {
                            m[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
                        }
                        if (!m.empty()) {
                            std::lock_guard<std::mutex> lk(state_mtx_);
                            if (doc_latest_cp_[d.doc_id] <= 0) doc_latest_cp_[d.doc_id] = s.checkpoint_id;
                            doc_layer_ext_map_[d.doc_id] = std::move(m);
                            populate_base_grid_locked(ax.get(), d.doc_id, meta.layers);
                            ax->doc_map_epoch.fetch_add(1, std::memory_order_release);
                            have_map = true;
                        }
                    }
                    // RC4: prefer stock CSP save (op_kind=11) or open (op_kind=10) checkpoints over
                    // legacy bg_compact (op_kind=12) checkpoints when seeding doc_base_previews!
                    if (!have_base_preview) {
                        if ((s.op_kind == 11 || s.op_kind == 10) && best_stock_preview_cp.empty()) {
                            best_stock_preview_cp = cp_path;
                        }
                        if (fallback_preview_cp.empty()) {
                            fallback_preview_cp = cp_path;
                        }
                    }
                    if (have_map && (have_base_preview || !best_stock_preview_cp.empty())) {
                        break;
                    }
                }
                if (!have_base_preview) {
                    const std::wstring& seed_cp = !best_stock_preview_cp.empty() ? best_stock_preview_cp : fallback_preview_cp;
                    if (!seed_cp.empty()) {
                        seed_base_preview_from_clip_bg(ax.get(), d.doc_id, seed_cp);
                    }
                }
            }
            return;
        }

        if (task.kind == BgTask::Kind::SnapshotCheckpoint) {
            if (task.source_clip.empty() || GetFileAttributesW(task.source_clip.c_str()) == INVALID_FILE_ATTRIBUTES) {
                return;
            }

            // Only Clip Studio's own backups may lie somewhere else than the drawing they are for. Any other copy comes
            // from the drawing's own file, or its history would get the contents of another drawing.
            if (task.reason != "idle_structural" && !history_util::path_matches_doc_id(task.doc_id, task.source_clip)) {
                bug_report::record_event(
                    bug_report::EvtSrc::Diag,
                    "History checkpoint refused: the file belongs to another drawing (doc=%s file=%s)",
                    task.doc_id.c_str(), history_util::doc_id_from_path(task.source_clip).c_str());
                return;
            }

            // Wait (on background thread only!) until CSP's outer .clip writer finishes writing
            // CHNKSQLi + CHNKFoot and backpatching CHNKHead+0x30 (sq_off != 0).
            // PWDBSQLiteChunk::Close fires BEFORE the outer writer writes CHNKFoot/CHNKHead, so
            // copying immediately would capture a half-finalized, unopenable .clip with sq_off==0!
            static constexpr DWORD kFinalizeDelaysMs[] = { 0u, 40u, 80u, 150u, 250u, 400u, 600u, 800u, 1000u };
            bool finalized = false;
            for (DWORD d_ms : kFinalizeDelaysMs) {
                if (give_way_to_stop(ax.get())) return;
                if (d_ms > 0u) Sleep(d_ms);
                if (is_clip_finalized_with_sqli(task.source_clip)) {
                    finalized = true;
                    break;
                }
            }
            if (!finalized) {
                if (!task.atomic_guard_path.empty()) {
                    bug_report::record_event(bug_report::EvtSrc::Diag, "Atomic guard preserved: clip not finalized");
                }
                return; // Never copy or register an unfinalized/truncated .clip file!
            }
            if (!task.atomic_guard_path.empty()) {
                verify_and_release_atomic_guard(task.source_clip, task.atomic_guard_path);
            }

            // Read CHNKSQLi metadata BEFORE copying multi-100MB CHNKExta so we can:
            //   1) Attribute RecoveryBackup files using RecoveryInfo(FilePath, CanvasName),
            //   2) Deduplicate twin PWDBSQLiteChunk::Close events within 3s without copying twice!
            ClipMetadata meta{};
            bool got_meta = extract_clip_metadata(task.source_clip, meta);

            std::string  eff_doc_id = task.doc_id;
            std::wstring eff_orig   = task.original_path;
            if (task.reason == "idle_structural") {
                const std::wstring stem = history_util::strip_extension(history_util::extract_filename(task.source_clip));
                if (got_meta && meta.has_recovery_info) {
                    if (!meta.recovery_file_path.empty()) {
                        eff_orig   = meta.recovery_file_path;
                        eff_doc_id = history_util::doc_id_from_path(eff_orig);
                    } else {
                        // Brand-new unsaved canvas! Keep its own stable timeline (never corrupt another doc!)
                        const std::wstring cname = !meta.recovery_canvas_name.empty()
                            ? meta.recovery_canvas_name
                            : (!stem.empty() ? stem : L"Untitled");
                        eff_doc_id = history_util::unsaved_canvas_doc_id(!stem.empty() ? stem : cname);
                        eff_orig   = history_util::unsaved_canvas_path(cname);
                    }
                } else {
                    // The backup does not say whose it is, and it need not be for the drawing in front. Its layers tell.
                    {
                        std::lock_guard<std::mutex> lk(state_mtx_);
                        eff_doc_id = owner_of_layers_locked(ax.get(), meta.layers, eff_doc_id);
                        if (eff_doc_id != task.doc_id) eff_orig.clear();
                        auto pit = ax->doc_paths.find(eff_doc_id);
                        if (pit != ax->doc_paths.end()) eff_orig = pit->second;
                    }
                    if (eff_doc_id.empty()) {
                        const std::wstring cname = !stem.empty() ? stem : L"Untitled";
                        eff_doc_id = history_util::unsaved_canvas_doc_id(cname);
                        eff_orig   = history_util::unsaved_canvas_path(cname);
                    } else if (!history_util::path_matches_doc_id(eff_doc_id, eff_orig)) {
                        eff_orig = store_.document_path(eff_doc_id);
                    }
                }
            }
            if (eff_doc_id.empty()) return;

            const int64_t src_size  = static_cast<int64_t>(history_util::file_size_bytes(task.source_clip));
            const int64_t src_mtime = history_util::file_mtime_epoch_sec(eff_orig);
            const uint64_t now_tick = GetTickCount64();
            bool have_map = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                have_map = (doc_layer_ext_map_.find(eff_doc_id) != doc_layer_ext_map_.end() &&
                            !doc_layer_ext_map_[eff_doc_id].empty());
                if (have_map &&
                    ax->last_cp_doc_id == eff_doc_id &&
                    ax->last_cp_file_size == src_size &&
                    ((src_mtime > 0 && ax->last_cp_src_mtime == src_mtime) ||
                     (now_tick - ax->last_cp_tick_ms) < 3000ULL)) {
                    return; // Identical (doc_id, file_size, mtime) already checkpointed -> skip duplicate copy (Issue #92)
                }
            }
            if (have_map && store_.has_matching_checkpoint(eff_doc_id, src_size, src_mtime)) {
                return;
            }

            const std::wstring doc_dir = store_.checkpoints_dir() + L"\\" + utf8_to_wide(eff_doc_id);
            history_util::ensure_directory_recursive(doc_dir);

            const int64_t now = history_util::utc_now_epoch_sec();
            wchar_t fname[96]{};
            std::swprintf(fname, 96, L"%lld_%u.clip", static_cast<long long>(now), static_cast<unsigned>(GetTickCount()));
            const std::wstring dst_cp = doc_dir + L"\\" + fname;

            if (!copy_file_with_retry(task.source_clip, dst_cp)) return;

            if (!got_meta || meta.layers.empty()) {
                got_meta = extract_clip_metadata(dst_cp, meta);
            }

            const int64_t cp_id = store_.register_checkpoint(eff_doc_id, eff_orig, dst_cp, task.reason, src_mtime);
            if (cp_id > 0) {
                seed_base_preview_from_clip_bg(ax.get(), eff_doc_id, dst_cp);
                std::unordered_map<std::string, std::pair<std::string, std::string>> m;
                for (auto& r : meta.layers) {
                    m[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
                }
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    doc_latest_cp_[eff_doc_id] = cp_id;
                    if (!m.empty()) {
                        doc_layer_ext_map_[eff_doc_id] = std::move(m);
                        populate_base_grid_locked(ax.get(), eff_doc_id, meta.layers);
                    }
                    ax->last_committed_tree_hash_by_doc.erase(eff_doc_id);
                    ax->doc_map_epoch.fetch_add(1, std::memory_order_release);
                    remember_doc_path_locked(ax.get(), eff_doc_id, eff_orig);
                    // A crash files the unsaved strokes under the published drawing. That is the one on screen, not
                    // simply the one whose checkpoint finished last.
                    if (!ax->pod_spans.empty() || !offscreen_spans_.empty()) {
                        std::string front_id;
                        int64_t     front_cp = 0;
                        resolve_matching_doc_id_locked(ax.get(), front_id, front_cp);
                    } else {
                        if (active_doc_.id().empty()) set_active_document_locked(ax.get(), eff_doc_id, eff_orig);
                        if (active_doc_.id() == eff_doc_id) publish_emergency_doc_pod(ax.get(), eff_doc_id, cp_id);
                    }
                    ax->last_cp_doc_id    = eff_doc_id;
                    ax->last_cp_file_size = src_size;
                    ax->last_cp_src_mtime = src_mtime;
                    ax->last_cp_tick_ms   = now_tick;
                    ax->last_cp_reason    = task.reason;
                }
                if (task.reason == "open" || task.reason == "save" || task.reason == "idle_structural") {
                    if (task.reason != "open" &&
                        last_edit_tick_.load(std::memory_order_acquire) <= ax->last_enqueued_cp_edit_tick.load(std::memory_order_acquire)) {
                        structural_dirty_.store(false, std::memory_order_relaxed);
                        ax->unbacked_edit_pending.store(false, std::memory_order_release);
                    }
                    ax->commits_since_cp.store(0u, std::memory_order_relaxed);
                    ax->last_cp_completed_ms.store(GetTickCount64(), std::memory_order_relaxed);
                }
                ax->store_mutation_seq.fetch_add(1, std::memory_order_release);

                if (stats_) {
                    stats_->history_checkpoints.fetch_add(1, std::memory_order_relaxed);
                    stats_->history_disk_bytes.store(store_.measure_total_bytes(), std::memory_order_relaxed);
                }
                // Keep store under budget after large checkpoints
                const uint64_t cap = static_cast<uint64_t>(budget_mb_.load(std::memory_order_relaxed)) * 1024ULL * 1024ULL;
                store_.prune_to_budget(cap, retention_days_.load(std::memory_order_relaxed));
            }
        } else if (task.kind == BgTask::Kind::CompactCheckpoint) {
            // 100% off-thread background .clip compaction (THREAD_MODE_BACKGROUND_BEGIN):
            // Splices accumulated 1-second WAL tile commits onto the base checkpoint .clip
            // with ZERO UI-thread work, ZERO wait cursor, ZERO freeze, and ZERO input blocking!
            int64_t target_cid = 0;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                auto it = ax->last_commit_id_by_doc.find(task.doc_id);
                if (it != ax->last_commit_id_by_doc.end()) target_cid = it->second;
            }
            // No edit of this drawing in this session: nothing to compact. The last edit of another one is not a substitute.
            if (task.doc_id.empty() || task.checkpoint_id <= 0 || target_cid <= 0) return;

            const std::wstring doc_dir = store_.checkpoints_dir() + L"\\" + utf8_to_wide(task.doc_id);
            history_util::ensure_directory_recursive(doc_dir);

            const int64_t now = history_util::utc_now_epoch_sec();
            wchar_t fname[96]{};
            std::swprintf(fname, 96, L"%lld_%u_cmp.clip", static_cast<long long>(now), static_cast<unsigned>(GetTickCount()));
            const std::wstring dst_cp = doc_dir + L"\\" + fname;

            std::string err;
            // RC4: NEVER run synthesize_legacy_commit_preview_bgra to overwrite CanvasPreview.ImageData!
            // Only replace the compacted .clip's embedded preview when target_cid itself has a verified-complete
            // LiveSnapshot preview; otherwise preserve the base checkpoint's intact CanvasPreview untouched!
            std::vector<uint8_t> existing_png;
            HistoryPreviewSource existing_src = HistoryPreviewSource::None;
            const bool has_live_snapshot =
                store_.get_snapshot_preview_png(target_cid, task.checkpoint_id, existing_png, nullptr, nullptr, &existing_src) &&
                existing_src == HistoryPreviewSource::LiveSnapshot &&
                existing_png.size() >= 16u;

            PreviewBlobInput rec_preview{};
            ClipSpliceStats cmp_stats{};
            if (!store_.reconstruct_snapshot_to_clip(
                    task.doc_id, target_cid, task.checkpoint_id, dst_cp, err,
                    nullptr, &rec_preview, has_live_snapshot, false, nullptr, &cmp_stats) ||
                !is_clip_finalized_with_sqli(dst_cp)) {
                bug_report::record_event(
                    bug_report::EvtSrc::Diag,
                    "History bg_compact failed: doc=%s cid=%lld cp=%lld err=%s (dup=%u fk=%u es=%u)",
                    task.doc_id.c_str(),
                    static_cast<long long>(target_cid),
                    static_cast<long long>(task.checkpoint_id),
                    err.empty() ? "finalize_check_failed" : err.c_str(),
                    cmp_stats.dup_main_ids_repaired, cmp_stats.layer_fks_repaired, cmp_stats.elem_scheme_synced);
                DeleteFileW(dst_cp.c_str());
                return;
            }
            const PreviewBlobInput* cp_prev_ptr = (has_live_snapshot && !rec_preview.png_bytes.empty())
                ? &rec_preview
                : nullptr;

            // The history keeps the file it has. The task's path only fills a gap, and only if it belongs to this drawing.
            std::wstring eff_orig = store_.document_path(task.doc_id);
            if (eff_orig.empty() && history_util::path_matches_doc_id(task.doc_id, task.original_path)) {
                eff_orig = task.original_path;
            }
            const int64_t src_mtime = eff_orig.empty() ? 0 : history_util::file_mtime_epoch_sec(eff_orig);
            const int64_t cp_id = store_.register_checkpoint(task.doc_id, eff_orig, dst_cp, "bg_compact", src_mtime, cp_prev_ptr);
            if (cp_id > 0) {
                if (!cp_prev_ptr) {
                    seed_base_preview_from_clip_bg(ax.get(), task.doc_id, dst_cp);
                }
                // Reload LayerUuid -> ExternalID map from the compacted .clip so any newly
                // synthesized raster layers promote immediately to real 40-char ExternalIDs!
                ClipMetadata cmp_meta{};
                std::unordered_map<std::string, std::pair<std::string, std::string>> new_map;
                if (extract_clip_metadata(dst_cp, cmp_meta) && !cmp_meta.layers.empty()) {
                    for (auto& r : cmp_meta.layers) {
                        new_map[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    doc_latest_cp_[task.doc_id] = cp_id;
                    remember_doc_path_locked(ax.get(), task.doc_id, eff_orig);
                    if (!new_map.empty()) {
                        doc_layer_ext_map_[task.doc_id] = std::move(new_map);
                        populate_base_grid_locked(ax.get(), task.doc_id, cmp_meta.layers);
                    }
                    ax->last_committed_tree_hash_by_doc.erase(task.doc_id);
                    ax->doc_map_epoch.fetch_add(1, std::memory_order_release);
                }
                ax->commits_since_cp.store(0u, std::memory_order_relaxed);
                ax->last_cp_completed_ms.store(GetTickCount64(), std::memory_order_relaxed);
                ax->unbacked_edit_pending.store(false, std::memory_order_release);
                ax->diag_bg_compacts.fetch_add(1, std::memory_order_relaxed);
                ax->store_mutation_seq.fetch_add(1, std::memory_order_release);

                if (stats_) {
                    stats_->history_checkpoints.fetch_add(1, std::memory_order_relaxed);
                    stats_->history_disk_bytes.store(store_.measure_total_bytes(), std::memory_order_relaxed);
                }
                const uint64_t cap = static_cast<uint64_t>(budget_mb_.load(std::memory_order_relaxed)) * 1024ULL * 1024ULL;
                store_.prune_to_budget(cap, retention_days_.load(std::memory_order_relaxed));
            } else {
                DeleteFileW(dst_cp.c_str());
            }
        } else if (task.kind == BgTask::Kind::WriteTileCommit) {
            PreviewBlobInput encoded_preview{};
            bool has_encoded_preview = false;
            if (task.reason.size() > 3u && task.reason.compare(0, 3, "pv:") == 0) {
                const uint64_t tok = std::strtoull(task.reason.c_str() + 3, nullptr, 10);
                PendingPreviewFrame pf{};
                bool found_pf = false;
                {
                    std::lock_guard<std::mutex> plk(ax->prev_mtx);
                    auto pit = ax->pending_previews.find(tok);
                    if (pit != ax->pending_previews.end()) {
                        pf = std::move(pit->second);
                        ax->pending_previews.erase(pit);
                        found_pf = true;
                    }
                }
                if (found_pf && pf.w > 0 && pf.h > 0 &&
                    pf.bgra.size() == static_cast<size_t>(pf.w) * static_cast<size_t>(pf.h) * 4u) {
                    if (encode_bgra_to_png_bytes(pf.bgra.data(), pf.w, pf.h, encoded_preview.png_bytes)) {
                        encoded_preview.width    = pf.w;
                        encoded_preview.height   = pf.h;
                        encoded_preview.canvas_w = pf.canvas_w;
                        encoded_preview.canvas_h = pf.canvas_h;
                        has_encoded_preview      = true;
                    }
                }
            }
            int64_t effective_cp_id = task.checkpoint_id;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                auto cit = doc_latest_cp_.find(task.doc_id);
                if (cit != doc_latest_cp_.end() && cit->second > effective_cp_id) {
                    effective_cp_id = cit->second;
                    ax->diag_compact_rebased.fetch_add(1, std::memory_order_relaxed);
                }
            }
            AuxState::PendingTreePayload pending_tree{};
            bool has_pending_tree = false;
            {
                const size_t tr_pos = task.reason.find("|tr:");
                if (tr_pos != std::string::npos) {
                    const uint64_t ttok = std::strtoull(task.reason.c_str() + tr_pos + 4u, nullptr, 10);
                    if (ttok != 0ULL) {
                        std::lock_guard<std::mutex> lk(state_mtx_);
                        auto pit = ax->pending_trees_by_tok.find(ttok);
                        if (pit != ax->pending_trees_by_tok.end() && pit->second.blob.size() >= 22u) {
                            pending_tree = std::move(pit->second);
                            ax->pending_trees_by_tok.erase(pit);
                            has_pending_tree = true;
                        }
                    }
                }
            }
            uint64_t bytes_written = 0, dedup_hits = 0;
            bool tree_stored = false;
            const int64_t cid = store_.append_tile_commit(
                task.doc_id, effective_cp_id, task.op_kind, task.is_structural, task.tiles,
                &bytes_written, &dedup_hits,
                has_encoded_preview ? &encoded_preview : nullptr,
                nullptr, 0,
                has_pending_tree ? &pending_tree.blob : nullptr,
                &tree_stored
            );
            if (cid > 0) {
                ax->last_commit_id.store(cid, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    ax->last_commit_id_by_doc[task.doc_id] = cid;
                    if (has_pending_tree) {
                        if (tree_stored) {
                            ax->last_committed_tree_hash_by_doc[task.doc_id] = pending_tree.hash;
                        } else {
                            auto qit = ax->last_queued_tree_hash_by_doc.find(task.doc_id);
                            if (qit != ax->last_queued_tree_hash_by_doc.end() && qit->second == pending_tree.hash) {
                                ax->last_queued_tree_hash_by_doc.erase(qit);
                            }
                            ax->last_committed_tree_hash_by_doc.erase(task.doc_id);
                        }
                    }
                }
                ax->commits_since_cp.fetch_add(1, std::memory_order_relaxed);
                ax->store_mutation_seq.fetch_add(1, std::memory_order_release);
                if (stats_) {
                    stats_->history_commits.fetch_add(1, std::memory_order_relaxed);
                    stats_->history_tiles_journaled.fetch_add(static_cast<uint64_t>(task.tiles.size()), std::memory_order_relaxed);
                    stats_->history_tiles_deduped.fetch_add(dedup_hits, std::memory_order_relaxed);
                    stats_->history_bytes_written.fetch_add(bytes_written, std::memory_order_relaxed);
                }
            } else if (has_pending_tree) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                auto qit = ax->last_queued_tree_hash_by_doc.find(task.doc_id);
                if (qit != ax->last_queued_tree_hash_by_doc.end() && qit->second == pending_tree.hash) {
                    ax->last_queued_tree_hash_by_doc.erase(qit);
                }
                ax->last_committed_tree_hash_by_doc.erase(task.doc_id);
            }
        } else if (task.kind == BgTask::Kind::AttachCommitPreview) {
            if (task.reason.size() > 3u && task.reason.compare(0, 3, "pv:") == 0 && !task.doc_id.empty()) {
                const uint64_t tok = std::strtoull(task.reason.c_str() + 3, nullptr, 10);
                PendingPreviewFrame pf{};
                bool found_pf = false;
                {
                    std::lock_guard<std::mutex> plk(ax->prev_mtx);
                    auto pit = ax->pending_previews.find(tok);
                    if (pit != ax->pending_previews.end()) {
                        pf = std::move(pit->second);
                        ax->pending_previews.erase(pit);
                        found_pf = true;
                    }
                }
                int64_t target_cid = 0;
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    auto dit = ax->last_commit_id_by_doc.find(task.doc_id);
                    if (dit != ax->last_commit_id_by_doc.end()) target_cid = dit->second;
                }
                if (found_pf && (target_cid > 0 || task.checkpoint_id > 0) && pf.w > 0 && pf.h > 0 &&
                    pf.bgra.size() == static_cast<size_t>(pf.w) * static_cast<size_t>(pf.h) * 4u) {
                    PreviewBlobInput encoded_preview{};
                    if (encode_bgra_to_png_bytes(pf.bgra.data(), pf.w, pf.h, encoded_preview.png_bytes)) {
                        encoded_preview.width    = pf.w;
                        encoded_preview.height   = pf.h;
                        encoded_preview.canvas_w = pf.canvas_w;
                        encoded_preview.canvas_h = pf.canvas_h;
                        uint64_t bytes_written = 0;
                        if (store_.attach_commit_preview(
                                target_cid, encoded_preview, &bytes_written,
                                task.doc_id, task.checkpoint_id, true /* backfill_burst */)) {
                            ax->store_mutation_seq.fetch_add(1, std::memory_order_release);
                            if (stats_ && bytes_written > 0) {
                                stats_->history_bytes_written.fetch_add(bytes_written, std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        } else if (task.kind == BgTask::Kind::RepairIdentities) {
            repair_document_identities_bg(ax.get());
        } else if (task.kind == BgTask::Kind::VerifyAtomicGuard) {
            if (!task.atomic_guard_path.empty() && !task.source_clip.empty()) {
                static constexpr DWORD kGuardDelaysMs[] = { 0u, 40u, 80u, 150u, 250u, 400u, 600u };
                for (DWORD d_ms : kGuardDelaysMs) {
                    if (give_way_to_stop(ax.get())) return;
                    if (d_ms > 0u) Sleep(d_ms);
                    if (is_clip_finalized_with_sqli(task.source_clip)) break;
                }
                verify_and_release_atomic_guard(task.source_clip, task.atomic_guard_path);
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
               contains_ci(path, L"\\RecoveryBackupForNewDocument\\") ||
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

    static LRESULT CALLBACK msg_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return msg_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT msg_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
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
            if (wp == kTimerIdleBackup) {
                KillTimer(hwnd, kTimerIdleBackup);
                self->on_idle_backup_timer_on_ui_thread();
                return 0;
            }
            if (wp == kTimerWorkerRestart) {
                KillTimer(hwnd, kTimerWorkerRestart); // set again by restart_worker while the old one is busy
                self->restart_worker_if_due(self->try_get_aux().get());
                return 0;
            }
            if (wp == kTimerDeferredPreview) {
                KillTimer(hwnd, kTimerDeferredPreview);
                self->flush_deferred_preview_on_ui_thread();
                return 0;
            }
        }
        if (self && msg == kMsgFlushDirty) {
            self->flush_dirty_tiles_on_ui_thread();
            return 0;
        }
        if (self && msg == kMsgArmTimers) {
            self->arm_timers_on_ui_thread(hwnd, wp != 0);
            return 0;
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
        bool allow_ack_dead_sessions = true;
        if (ans == 1) {
            std::vector<std::wstring> recovered_paths;
            size_t failed_count = 0u;
            size_t degraded_count = 0u;
            std::string first_err;
            for (const auto& it : items) {
                const int64_t now = history_util::utc_now_epoch_sec();
                const std::wstring base = recovered_copy_stem(it.display_name);
                const std::wstring out_clip = make_unique_recovered_clip_path(store_.recovered_dir(), base, L"recovered", now);
                std::string err;
                ClipSpliceStats sp_stats{};
                size_t skipped_corrupt = 0u;
                bool degraded = false;
                bool ok = false;
                if (!it.atomic_backup_path.empty()) {
                    ok = (CopyFileW(it.atomic_backup_path.c_str(), out_clip.c_str(), FALSE) != 0);
                    if (ok) DeleteFileW(it.atomic_backup_path.c_str());
                    else err = "Failed copying pre-save atomic backup";
                } else {
                    ok = store_.reconstruct_snapshot_to_clip(it.doc_id, it.latest_commit_id, it.latest_checkpoint_id, out_clip, err, nullptr, nullptr, true, true, &skipped_corrupt, &sp_stats, &degraded);
                }
                if (ok) {
                    recovered_paths.push_back(out_clip);
                    if (stats_) stats_->history_recoveries.fetch_add(1, std::memory_order_relaxed);
                    if (degraded) {
                        ++degraded_count;
                        bug_report::record_event(
                            bug_report::EvtSrc::Diag,
                            "Crash recovery degraded (partial): doc=%s cid=%lld cp=%lld skipped_corrupt=%zu err=%s",
                            it.doc_id.c_str(),
                            static_cast<long long>(it.latest_commit_id),
                            static_cast<long long>(it.latest_checkpoint_id),
                            skipped_corrupt,
                            err.empty() ? "base_checkpoint_fallback" : err.c_str());
                    }
                } else {
                    ++failed_count;
                    if (first_err.empty()) first_err = err.empty() ? "Unknown recovery error" : err;
                    bug_report::record_event(
                        bug_report::EvtSrc::Diag,
                        "Crash recovery failed: doc=%s cid=%lld cp=%lld err=%s (dup=%u fk=%u es=%u)",
                        it.doc_id.c_str(),
                        static_cast<long long>(it.latest_commit_id),
                        static_cast<long long>(it.latest_checkpoint_id),
                        err.empty() ? "unknown" : err.c_str(),
                        sp_stats.dup_main_ids_repaired, sp_stats.layer_fks_repaired, sp_stats.elem_scheme_synced);
                }
            }
            for (const auto& rp : recovered_paths) {
                open_clip_directly_in_csp(rp);
            }
            if (failed_count > 0u || degraded_count > 0u) {
                allow_ack_dead_sessions = false;
                CspModalDialogDesc fdlg{};
                fdlg.title = L"CSP-Turbo Crash Recovery";
                if (failed_count > 0u) {
                    fdlg.heading = L"Some Files Could Not Be Recovered";
                    fdlg.body    = std::to_wstring(failed_count) + L" file(s) failed automatic recovery" +
                                   (degraded_count > 0u ? (L" and " + std::to_wstring(degraded_count) + L" recovered only partially") : L"") +
                                   L". Backups were kept in Time-Travel History.\n\nDetails: " + utf8_to_wide(first_err);
                    fdlg.icon    = CspDialogIcon::Error;
                } else {
                    fdlg.heading = L"Partial Crash Recovery Completed";
                    fdlg.body    = std::to_wstring(degraded_count) + L" file(s) fell back to an earlier checkpoint or skipped unreadable tiles. Original backups were kept in Time-Travel History.";
                    fdlg.icon    = CspDialogIcon::Warning;
                }
                fdlg.btn1 = L"OK";
                show_csp_modal_dialog(GetActiveWindow(), query_csp_theme(exe_base_), fdlg);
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
        if (allow_ack_dead_sessions) {
            store_.acknowledge_all_dead_crash_sessions();
        }
    }

    // ------------------------------------------------------------------------
    // Native CSP Dockable Time-Travel History Browser (100% Double-Buffered)
    // ------------------------------------------------------------------------
    // Live Composited Canvas Thumbnail Capture & Background PNG Encoding
    // ------------------------------------------------------------------------
    struct TileDirtyEntryPod {
        int32_t  tx       = 0;
        int32_t  ty       = 0;
        uint32_t idx      = 0;
        uint32_t wgen     = 0;
        uint64_t sig      = 0;
        bool     priority = false;
    };

    struct OffscreenMetaPod {
        int32_t          w            = 0;
        int32_t          h            = 0;
        int32_t          tw           = 0;
        int32_t          th           = 0;
        int32_t          tiles_x      = 0;
        int32_t          tiles_y      = 0;
        int32_t          bpc          = 0;
        int32_t          default_fill = 0;
        bool             unlocked     = false;
        const uint8_t*   te_beg       = nullptr;
        size_t           te_cnt       = 0;
    };

    static bool read_offscreen_meta_seh(const void* off, OffscreenMetaPod& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!off || reinterpret_cast<uintptr_t>(off) < 0x10000ULL) return false;
        __try {
            const auto* p = reinterpret_cast<const uint8_t*>(off);
            out.w            = *reinterpret_cast<const int32_t*>(p + 0x60);
            out.h            = *reinterpret_cast<const int32_t*>(p + 0x64);
            // Verified against PWOffscreen::GetTileW (0xE957E0: [rcx+0xC0]) / GetTileH (0x10CBAB0: [rcx+0xC4]).
            // Note: +0x68..+0x8F is cached content-bounds rect, zeroed by LockRect/ResizeOrAlloc!
            out.tw           = *reinterpret_cast<const int32_t*>(p + 0xC0);
            out.th           = *reinterpret_cast<const int32_t*>(p + 0xC4);
            out.tiles_x      = *reinterpret_cast<const int32_t*>(p + 0x90);
            out.tiles_y      = *reinterpret_cast<const int32_t*>(p + 0x94);
            out.bpc          = *reinterpret_cast<const int32_t*>(p + 0x9C);
            // Verified @ PWOffscreen::GetTileBuffer (0x143455D3F): non-zero default_fill synthesizes
            // solid tiles even when te+0x38 == nullptr!
            out.default_fill = *reinterpret_cast<const int32_t*>(p + 0xD8);
            const void* lbeg = *reinterpret_cast<void* const*>(p + 0x118);
            const void* lend = *reinterpret_cast<void* const*>(p + 0x120);
            out.unlocked     = (lbeg == lend);
            const uintptr_t tb = *reinterpret_cast<const uintptr_t*>(p + 0x100);
            const uintptr_t te = *reinterpret_cast<const uintptr_t*>(p + 0x108);
            if (out.w <= 0 || out.h <= 0 || out.w > 32768 || out.h > 32768) return false;
            if (out.tw <= 0 || out.tw > 1024 || out.th <= 0 || out.th > 1024) return false;
            if (out.tiles_x <= 0 || out.tiles_y <= 0 || out.tiles_x > 512 || out.tiles_y > 512) return false;
            if (tb < 0x10000ULL || te <= tb || ((te - tb) % 0x48u) != 0) return false;
            out.te_beg = reinterpret_cast<const uint8_t*>(tb);
            out.te_cnt = static_cast<size_t>((te - tb) / 0x48u);
            return out.te_cnt >= static_cast<size_t>(out.tiles_x) * static_cast<size_t>(out.tiles_y);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static int32_t read_mip_num_levels_seh(void* mc_px) noexcept {
        if (!mc_px || reinterpret_cast<uintptr_t>(mc_px) < 0x10000ULL) return 0;
        __try {
            const auto* mc  = reinterpret_cast<const uint8_t*>(mc_px);
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mc + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mc + 0x70);
            if (!beg || end <= beg || reinterpret_cast<uintptr_t>(beg) < 0x10000ULL) return 0;
            const ptrdiff_t n = end - beg;
            return (n > 0 && n <= 16) ? static_cast<int32_t>(n) : 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    static bool read_mip_level_sp_seh(GetMipLevelFn fn_get, void* mc_px, int32_t level, BoostSharedPtr& out_sp) noexcept {
        out_sp = { nullptr, nullptr };
        if (!fn_get || !mc_px || level < 0) return false;
        __try {
            const auto* mc = reinterpret_cast<const uint8_t*>(mc_px);
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mc + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mc + 0x70);
            if (!beg || end <= beg || reinterpret_cast<uintptr_t>(beg) < 0x10000ULL) return false;
            const ptrdiff_t n = end - beg;
            if (level >= n) return false;
            fn_get(mc_px, &out_sp, level);
            return out_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = { nullptr, nullptr };
            return false;
        }
    }

    static bool read_tile_clean_sig_seh(
        const uint8_t* te, const void* off,
        bool& out_clean, bool& out_is_empty, uint64_t& out_sig, uint32_t& out_wgen
    ) noexcept {
        out_clean    = false;
        out_is_empty = false;
        out_sig      = 0ULL;
        out_wgen     = 0u;
        __try {
            const uint32_t tflags = *reinterpret_cast<const uint32_t*>(te + 0x14);
            const int32_t  dx0    = *reinterpret_cast<const int32_t*>(te + 0x18);
            const int32_t  dy0    = *reinterpret_cast<const int32_t*>(te + 0x1C);
            const int32_t  dx1    = *reinterpret_cast<const int32_t*>(te + 0x20);
            const int32_t  dy1    = *reinterpret_cast<const int32_t*>(te + 0x24);
            const uint32_t wgen   = *reinterpret_cast<const uint32_t*>(te + 0x30);
            const void*    blk    = *reinterpret_cast<const void* const*>(te + 0x38);
            const bool     clean  = !(dx0 < dx1 && dy0 < dy1);
            const bool     valid  = ((tflags >> 28) & 1u) != 0u;
            // RC5: valid & clean tiles with blk == nullptr are cleanly composited empty/transparent tiles!
            out_clean    = (clean && valid);
            out_is_empty = (blk == nullptr);
            if (out_clean) {
                out_wgen = wgen;
                const uint64_t blk_mix = blk
                    ? (reinterpret_cast<uintptr_t>(blk) * 0xBF58476D1CE4E5B9ULL)
                    : 0x55AA55AA11223344ULL;
                out_sig  = (reinterpret_cast<uintptr_t>(off) * 0x9E3779B97F4A7C15ULL) ^
                           (static_cast<uint64_t>(wgen) << 17) ^
                           blk_mix;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_clean    = false;
            out_is_empty = false;
            out_sig      = 0ULL;
            out_wgen     = 0u;
            return false;
        }
    }

    static uint32_t sync_tiles_to_preview_seh(
        const AuxState*          ax,
        void*                    lvl_off,
        const OffscreenMetaPod&  meta,
        const TileDirtyEntryPod* tiles,
        size_t                   tile_count,
        const int32_t            lock_rc[4],
        uint8_t*                 dst_bgra,
        int32_t                  dst_w,
        int32_t                  dst_h,
        uint64_t*                tile_sigs,
        size_t                   tile_sigs_len,
        LARGE_INTEGER            qpc_freq,
        LARGE_INTEGER            qpc_t0,
        uint32_t                 budget_us
    ) noexcept {
        if (!ax || !lvl_off || !tiles || tile_count == 0u || !dst_bgra || dst_w <= 0 || dst_h <= 0) return 0u;
        if (!ax->fn_acc_ctor || !ax->fn_acc_dtor || !ax->fn_acc_lock_rect || !ax->fn_acc_seek ||
            !ax->fn_acc_rgb_ptr || !ax->fn_acc_rgb_str || !ax->fn_acc_rgb_bpp) {
            return 0u;
        }
        // CRITICAL: CSP 5.2.1.0 TileAcc::Ctor writes through +0x138; buffer must be >= 0x180!
        alignas(16) uint8_t acc[0x180]{};
        bool constructed = false;
        uint32_t synced = 0u;
        __try {
            ax->fn_acc_ctor(acc, lvl_off);
            constructed = true;
            if (ax->fn_acc_lock_rect(acc, 0, lock_rc) != 0) {
                for (size_t i = 0; i < tile_count; ++i) {
                    if (i > 0u && (i & 3u) == 0u) {
                        if (is_input_button_down(ax, false)) break;
                        LARGE_INTEGER now_q{};
                        QueryPerformanceCounter(&now_q);
                        if (qpc_freq.QuadPart > 0 && now_q.QuadPart > qpc_t0.QuadPart) {
                            const uint32_t us = static_cast<uint32_t>(((now_q.QuadPart - qpc_t0.QuadPart) * 1000000LL) / qpc_freq.QuadPart);
                            if (us >= budget_us) break;
                        }
                    }
                    const int32_t ix0 = tiles[i].tx * meta.tw;
                    const int32_t iy0 = tiles[i].ty * meta.th;
                    const int32_t ix1 = std::min<int32_t>(ix0 + meta.tw, meta.w);
                    const int32_t iy1 = std::min<int32_t>(iy0 + meta.th, meta.h);
                    const int32_t rw  = ix1 - ix0;
                    const int32_t rh  = iy1 - iy0;
                    if (rw <= 0 || rh <= 0) continue;
                    if (ax->fn_acc_seek(acc, ix0, iy0) == 0) continue;

                    const uint8_t* rptr = ax->fn_acc_rgb_ptr(acc);
                    const int32_t  rstr = ax->fn_acc_rgb_str(acc);
                    const int32_t  rbpp = ax->fn_acc_rgb_bpp(acc);
                    if (!rptr || rbpp != 4 || rstr < rw * 4) continue;

                    const uint8_t* aptr = ax->fn_acc_alpha_ptr ? ax->fn_acc_alpha_ptr(acc) : nullptr;
                    const int32_t  astr = ax->fn_acc_alpha_str ? ax->fn_acc_alpha_str(acc) : 0;
                    const int32_t  abpp = ax->fn_acc_alpha_bpp ? ax->fn_acc_alpha_bpp(acc) : 0;
                    const bool     has_a = (aptr != nullptr && abpp == 1 && astr >= rw);

                    const int32_t px0 = std::max<int32_t>(0, static_cast<int32_t>((static_cast<int64_t>(ix0) * dst_w) / meta.w));
                    const int32_t py0 = std::max<int32_t>(0, static_cast<int32_t>((static_cast<int64_t>(iy0) * dst_h) / meta.h));
                    const int32_t px1 = std::min<int32_t>(dst_w, static_cast<int32_t>((static_cast<int64_t>(ix1) * dst_w + meta.w - 1) / meta.w));
                    const int32_t py1 = std::min<int32_t>(dst_h, static_cast<int32_t>((static_cast<int64_t>(iy1) * dst_h + meta.h - 1) / meta.h));

                    for (int32_t py = py0; py < py1; ++py) {
                        int32_t sy0 = static_cast<int32_t>((static_cast<int64_t>(py) * meta.h) / dst_h) - iy0;
                        int32_t sy1 = static_cast<int32_t>((static_cast<int64_t>(py + 1) * meta.h + dst_h - 1) / dst_h) - iy0;
                        if (sy0 < 0) sy0 = 0;
                        if (sy1 > rh) sy1 = rh;
                        if (sy1 <= sy0) { sy0 = std::clamp(sy0, 0, rh - 1); sy1 = sy0 + 1; }
                        const int32_t step_y = std::max<int32_t>(1, (sy1 - sy0 + 3) / 4);

                        uint8_t* drow = dst_bgra + static_cast<size_t>(py) * static_cast<size_t>(dst_w) * 4u;
                        for (int32_t px = px0; px < px1; ++px) {
                            int32_t sx0 = static_cast<int32_t>((static_cast<int64_t>(px) * meta.w) / dst_w) - ix0;
                            int32_t sx1 = static_cast<int32_t>((static_cast<int64_t>(px + 1) * meta.w + dst_w - 1) / dst_w) - ix0;
                            if (sx0 < 0) sx0 = 0;
                            if (sx1 > rw) sx1 = rw;
                            if (sx1 <= sx0) { sx0 = std::clamp(sx0, 0, rw - 1); sx1 = sx0 + 1; }
                            const int32_t step_x = std::max<int32_t>(1, (sx1 - sx0 + 3) / 4);

                            uint32_t sum_b = 0, sum_g = 0, sum_r = 0, sum_a = 0, cnt = 0;
                            for (int32_t sy = sy0; sy < sy1; sy += step_y) {
                                const uint8_t* sr = rptr + static_cast<int64_t>(sy) * rstr;
                                const uint8_t* sa = has_a ? (aptr + static_cast<int64_t>(sy) * astr) : nullptr;
                                for (int32_t sx = sx0; sx < sx1; sx += step_x) {
                                    const uint32_t a = sa ? static_cast<uint32_t>(sa[sx]) : 255u;
                                    const uint8_t* p = sr + static_cast<size_t>(sx) * 4u;
                                    sum_b += static_cast<uint32_t>(p[0]) * a;
                                    sum_g += static_cast<uint32_t>(p[1]) * a;
                                    sum_r += static_cast<uint32_t>(p[2]) * a;
                                    sum_a += a;
                                    ++cnt;
                                }
                            }
                            uint8_t* dp = drow + static_cast<size_t>(px) * 4u;
                            if (cnt == 0u || sum_a == 0u) {
                                dp[0] = dp[1] = dp[2] = dp[3] = 0u;
                            } else {
                                dp[0] = static_cast<uint8_t>((sum_b + (sum_a >> 1)) / sum_a);
                                dp[1] = static_cast<uint8_t>((sum_g + (sum_a >> 1)) / sum_a);
                                dp[2] = static_cast<uint8_t>((sum_r + (sum_a >> 1)) / sum_a);
                                dp[3] = static_cast<uint8_t>((sum_a + (cnt >> 1)) / cnt);
                            }
                        }
                    }

                    if (tiles[i].idx < tile_sigs_len) {
                        tile_sigs[tiles[i].idx] = tiles[i].sig;
                    }
                    ++synced;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            synced = 0u;
        }
        if (constructed) {
            __try { ax->fn_acc_dtor(acc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return synced;
    }

    static void rescale_bgra_nearest(
        const uint8_t* src, int32_t sw, int32_t sh,
        uint8_t* dst, int32_t dw, int32_t dh
    ) noexcept {
        if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
        if (sw == dw && sh == dh) {
            std::memcpy(dst, src, static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
            return;
        }
        for (int32_t y = 0; y < dh; ++y) {
            const int32_t sy = std::min<int32_t>(sh - 1, static_cast<int32_t>((static_cast<int64_t>(y) * sh) / dh));
            const uint8_t* sr = src + static_cast<size_t>(sy) * static_cast<size_t>(sw) * 4u;
            uint8_t* dr = dst + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;
            for (int32_t x = 0; x < dw; ++x) {
                const int32_t sx = std::min<int32_t>(sw - 1, static_cast<int32_t>((static_cast<int64_t>(x) * sw) / dw));
                std::memcpy(dr + static_cast<size_t>(x) * 4u, sr + static_cast<size_t>(sx) * 4u, 4u);
            }
        }
    }

    // Guard against invoking Tier-2 composite while a visible 3D layer (prop 0x0191) has unrendered/dirty tiles.
    static bool has_unrendered_visible_3d_layer_seh(const AuxState* ax, const uint8_t* root_layer) noexcept {
        if (!ax || !root_layer || !ax->fn_layer_has_prop) return false;
        __try {
            struct Frame { const uint8_t* node; int32_t depth; };
            Frame stk[64]{};
            int sp = 0;
            stk[sp++] = Frame{ root_layer, 0 };
            int visited = 0;
            while (sp > 0 && visited < 512) {
                const Frame f = stk[--sp];
                const uint8_t* n = f.node;
                if (!n || reinterpret_cast<uintptr_t>(n) < 0x10000ULL) continue;
                ++visited;
                if (ax->fn_layer_eff_vis && ax->fn_layer_eff_vis(n) == 0) continue;
                if (ax->fn_layer_has_prop(n, 0x0191u) != 0) {
                    const uint8_t* mip = *reinterpret_cast<const uint8_t* const*>(n + 0xB8);
                    if (!mip || reinterpret_cast<uintptr_t>(mip) < 0x10000ULL) return true;
                    const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x68);
                    const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x70);
                    if (!beg || end <= beg || !beg[0].ptr) return true;
                    const uint8_t* off = *reinterpret_cast<const uint8_t* const*>(
                        reinterpret_cast<const uint8_t*>(beg[0].ptr) + 0x68);
                    OffscreenMetaPod om{};
                    if (!read_offscreen_meta_seh(off, om)) return true;
                    const size_t total = static_cast<size_t>(om.tiles_x) * static_cast<size_t>(om.tiles_y);
                    for (size_t i = 0; i < total; ++i) {
                        bool cl = false, emp = false;
                        uint64_t sg = 0; uint32_t wg = 0;
                        if (!read_tile_clean_sig_seh(om.te_beg + i * 0x48u, off, cl, emp, sg, wg) || !cl) {
                            return true;
                        }
                    }
                }
                if (f.depth < 16) {
                    const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(n + g_csp_structs.pwlayer_children_beg);
                    const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(n + g_csp_structs.pwlayer_children_end);
                    if (cb && ce > cb && reinterpret_cast<uintptr_t>(cb) >= 0x10000ULL) {
                        const ptrdiff_t cnt = std::min<ptrdiff_t>(ce - cb, 256);
                        for (ptrdiff_t i = 0; i < cnt && sp < 64; ++i) {
                            if (cb[i].ptr) stk[sp++] = Frame{ reinterpret_cast<const uint8_t*>(cb[i].ptr), f.depth + 1 };
                        }
                    }
                }
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    static bool ensure_tier2_offscreen_seh(AuxState* ax, int32_t tw, int32_t th) noexcept {
        if (!ax || tw <= 0 || th <= 0 || tw > 256 || th > 256) return false;
        if (ax->tier2_off_sp.ptr && ax->tier2_off_w == tw && ax->tier2_off_h == th) {
            return true;
        }
        if (!ax->fn_off_create || !ax->fn_off_init_rgba) return false;
        release_tier2_offscreen(ax);
        BoostSharedPtr sp{ nullptr, nullptr };
        __try {
            ax->fn_off_create(&sp);
            if (!sp.ptr) {
                if (sp.ctrl) release_strong_ctrl_seh(sp.ctrl);
                return false;
            }
            ax->fn_off_init_rgba(sp.ptr, tw, th, 1);
            ax->tier2_off_sp = sp;
            ax->tier2_off_w  = tw;
            ax->tier2_off_h  = th;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (sp.ctrl) release_strong_ctrl_seh(sp.ctrl);
            ax->tier2_off_sp = { nullptr, nullptr };
            ax->tier2_off_w  = 0;
            ax->tier2_off_h  = 0;
            return false;
        }
    }

    static bool read_root_sp_from_lm_seh(
        void* lm_px, const uint8_t* expected_root, BoostSharedPtr& out_root_sp
    ) noexcept {
        out_root_sp = { nullptr, nullptr };
        if (!lm_px || !expected_root) return false;
        __try {
            const auto* lm = reinterpret_cast<const uint8_t*>(lm_px);
            void* root_ptr  = *reinterpret_cast<void* const*>(lm + 0x08);
            void* root_ctrl = *reinterpret_cast<void* const*>(lm + 0x10);
            if (root_ptr != expected_root || !root_ctrl ||
                reinterpret_cast<uintptr_t>(root_ctrl) < 0x10000ULL) {
                return false;
            }
            if (!try_lock_weak_to_strong_seh(root_ctrl)) return false;
            out_root_sp.ptr  = root_ptr;
            out_root_sp.ctrl = reinterpret_cast<uint8_t*>(root_ctrl);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_root_sp = { nullptr, nullptr };
            return false;
        }
    }

    static bool run_tier2_direct_composite_seh(
        const AuxState*       ax,
        const BoostSharedPtr& held_root_sp,
        void*                 dst_off,
        int32_t               tw,
        int32_t               th,
        double                zoom_pct
    ) noexcept {
        if (!ax || !ax->preview_host_cbs.orig_composite_stack ||
            !ax->fn_layer_ren_ctor || !ax->fn_layer_ren_dtor ||
            !ax->fn_blk_ren_ctor || !ax->fn_blk_ren_dtor ||
            !held_root_sp.ptr || !held_root_sp.ctrl || !dst_off) {
            return false;
        }
        // Acquire callee-owned strong ref right before entering CompositeLayerStackIntoOffscreen
        if (!try_lock_weak_to_strong_seh(held_root_sp.ctrl)) return false;
        BoostSharedPtr sp_root_copy = held_root_sp;

        alignas(16) uint8_t br_buf[0x100]{};
        alignas(16) uint8_t ren_buf[0x200]{};
        bool br_ok = false, ren_ok = false, comp_ok = false;
        __try {
            ax->fn_blk_ren_ctor(br_buf);
            br_ok = true;
            ax->fn_layer_ren_ctor(ren_buf);
            ren_ok = true;

            const int32_t tile_rect[4] = { 0, 0, tw, th };
            const uint8_t bg_zero[12]{};
            ax->preview_host_cbs.orig_composite_stack(
                ren_buf, &sp_root_copy, tile_rect, dst_off, nullptr, br_buf,
                zoom_pct, 0 /* fill_bg */, bg_zero, 0, 0, 0, 0
            );
            comp_ok = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            comp_ok = false;
        }
        if (ren_ok) {
            __try { ax->fn_layer_ren_dtor(ren_buf); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (br_ok) {
            __try { ax->fn_blk_ren_dtor(br_buf); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return comp_ok;
    }

    static bool read_single_tile_offscreen_bgra_seh(
        const AuxState* ax,
        void*           off,
        int32_t         tw,
        int32_t         th,
        uint8_t*        dst_bgra
    ) noexcept {
        if (!ax || !off || !dst_bgra || tw <= 0 || th <= 0 || tw > 256 || th > 256) return false;
        OffscreenMetaPod meta{};
        if (!read_offscreen_meta_seh(off, meta) || meta.bpc != 1 || meta.default_fill != 0) return false;
        if (meta.w < tw || meta.h < th) return false;

        // Check tile (0,0): if validly empty (blk == nullptr), leave dst_bgra all-zero transparent!
        bool clean = false, is_empty = false;
        uint64_t sig = 0; uint32_t wgen = 0;
        if (!read_tile_clean_sig_seh(meta.te_beg, off, clean, is_empty, sig, wgen)) return false;
        if (is_empty) {
            std::memset(dst_bgra, 0, static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u);
            return true;
        }
        if (!ax->fn_acc_ctor || !ax->fn_acc_dtor || !ax->fn_acc_lock_rect || !ax->fn_acc_seek ||
            !ax->fn_acc_rgb_ptr || !ax->fn_acc_rgb_str || !ax->fn_acc_rgb_bpp) {
            return false;
        }
        alignas(16) uint8_t acc[0x180]{};
        bool constructed = false;
        bool ok = false;
        __try {
            ax->fn_acc_ctor(acc, off);
            constructed = true;
            const int32_t lock_rc[4] = { 0, 0, tw, th };
            if (ax->fn_acc_lock_rect(acc, 0, lock_rc) != 0 && ax->fn_acc_seek(acc, 0, 0) != 0) {
                const uint8_t* rptr = ax->fn_acc_rgb_ptr(acc);
                const int32_t  rstr = ax->fn_acc_rgb_str(acc);
                const int32_t  rbpp = ax->fn_acc_rgb_bpp(acc);
                if (rptr && rbpp == 4 && rstr >= tw * 4) {
                    const uint8_t* aptr = ax->fn_acc_alpha_ptr ? ax->fn_acc_alpha_ptr(acc) : nullptr;
                    const int32_t  astr = ax->fn_acc_alpha_str ? ax->fn_acc_alpha_str(acc) : 0;
                    const int32_t  abpp = ax->fn_acc_alpha_bpp ? ax->fn_acc_alpha_bpp(acc) : 0;
                    const bool has_a = (aptr != nullptr && abpp == 1 && astr >= tw);
                    for (int32_t y = 0; y < th; ++y) {
                        const uint8_t* sr = rptr + static_cast<int64_t>(y) * rstr;
                        const uint8_t* sa = has_a ? (aptr + static_cast<int64_t>(y) * astr) : nullptr;
                        uint8_t* dr = dst_bgra + static_cast<size_t>(y) * static_cast<size_t>(tw) * 4u;
                        for (int32_t x = 0; x < tw; ++x) {
                            const uint8_t a = sa ? sa[x] : 255u;
                            if (a == 0u) {
                                dr[x * 4 + 0] = 0u;
                                dr[x * 4 + 1] = 0u;
                                dr[x * 4 + 2] = 0u;
                                dr[x * 4 + 3] = 0u;
                            } else {
                                dr[x * 4 + 0] = sr[x * 4 + 0];
                                dr[x * 4 + 1] = sr[x * 4 + 1];
                                dr[x * 4 + 2] = sr[x * 4 + 2];
                                dr[x * 4 + 3] = a;
                            }
                        }
                    }
                    ok = true;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if (constructed) {
            __try { ax->fn_acc_dtor(acc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return ok;
    }

    // Two-Tier Full-Canvas Live Preview Capture (fixes RC1, RC2, RC5, RC6):
    //   - NEVER commits a partial/half-synced incremental viewport frame!
    //   - Tier 1 (~50 us): Reads 100%-clean post-edit full-canvas mip level from Navigator/Main CanvasMipChain
    //     (strict paint_tick_ms >= last_ed, default_fill == 0, clears empty blk==nullptr tiles, no 24-tile cap).
    //   - Tier 2 (~0.2..1.5 ms): Single-shot 1-tile full-canvas composite into a cached private <=256x256
    //     PWOffscreen via g_orig_composite_stack inside an isolated scope (zero viewport/cache mutation!).
    bool capture_live_preview_frame_on_ui_thread(
        AuxState*                   ax,
        const uint8_t*              root_layer,
        const std::string&          doc_id,
        const std::vector<int32_t>& /*dirty_canvas_boxes_flat*/,
        PendingPreviewFrame&        out_frame,
        uint32_t                    budget_us
    ) {
        out_frame = {};
        if (!ax || !root_layer || doc_id.empty()) return false;

        LARGE_INTEGER qpc_freq{}, qpc_t0{};
        QueryPerformanceFrequency(&qpc_freq);
        QueryPerformanceCounter(&qpc_t0);
        auto elapsed_us = [&]() noexcept -> uint32_t {
            LARGE_INTEGER now_q{};
            QueryPerformanceCounter(&now_q);
            if (qpc_freq.QuadPart <= 0 || now_q.QuadPart <= qpc_t0.QuadPart) return 0u;
            return static_cast<uint32_t>(((now_q.QuadPart - qpc_t0.QuadPart) * 1000000LL) / qpc_freq.QuadPart);
        };

        struct StrongGuard {
            void* ctrl = nullptr;
            ~StrongGuard() { if (ctrl) release_strong_ctrl_seh(ctrl); }
        };

        // Snapshot weak refs for this exact root_layer (never mix tabs!)
        MipChainWeakSlot main_s{}, nav_s{};
        void* lm_px   = nullptr;
        void* lm_ctrl = nullptr;
        {
            std::lock_guard<std::mutex> lk(ax->mip_mtx);
            auto it = ax->mip_refs.find(root_layer);
            if (it == ax->mip_refs.end()) {
                ax->diag_prev_fail.fetch_add(1, std::memory_order_relaxed);
                ax->diag_prev_fail_mask.fetch_or(1u << 0, std::memory_order_relaxed);
                return false;
            }
            main_s  = it->second.main_mip;
            nav_s   = it->second.nav_mip;
            lm_px   = it->second.lm_px;
            lm_ctrl = it->second.lm_ctrl;
        }

        const uint64_t last_ed = last_edit_tick_.load(std::memory_order_acquire);
        int32_t canvas_w = 0;
        int32_t canvas_h = 0;

        auto probe_canvas_dims = [&](const MipChainWeakSlot& slot) noexcept {
            if (canvas_w > 0 && canvas_h > 0) return;
            if (!slot.px || !slot.ctrl || !ax->fn_get_mip_lvl) return;
            if (!try_lock_weak_to_strong_seh(slot.ctrl)) return;
            StrongGuard mcg{ slot.ctrl };
            BoostSharedPtr sp0{ nullptr, nullptr };
            if (read_mip_level_sp_seh(ax->fn_get_mip_lvl, slot.px, 0, sp0) && sp0.ptr) {
                OffscreenMetaPod m0{};
                if (read_offscreen_meta_seh(sp0.ptr, m0)) {
                    canvas_w = m0.w;
                    canvas_h = m0.h;
                }
            }
            if (sp0.ctrl) release_strong_ctrl_seh(sp0.ctrl);
        };

        // --------------------------------------------------------------------
        // TIER 1: 100%-Clean Post-Edit Full-Canvas Mip Read (~50 us, zero composite)
        // --------------------------------------------------------------------
        if (ax->fn_get_mip_lvl && ax->fn_acc_ctor) {
            const MipChainWeakSlot* cands[2] = { &nav_s, &main_s };
            for (const MipChainWeakSlot* c : cands) {
                if (!c->px || !c->ctrl) continue;
                if (!try_lock_weak_to_strong_seh(c->ctrl)) continue;
                StrongGuard mc_guard{ c->ctrl };

                // Always harvest exact level-0 canvas dims even if this slot predates last_ed
                if (canvas_w <= 0 || canvas_h <= 0) {
                    BoostSharedPtr sp0{ nullptr, nullptr };
                    if (read_mip_level_sp_seh(ax->fn_get_mip_lvl, c->px, 0, sp0) && sp0.ptr) {
                        OffscreenMetaPod m0{};
                        if (read_offscreen_meta_seh(sp0.ptr, m0)) {
                            canvas_w = m0.w;
                            canvas_h = m0.h;
                        }
                    }
                    if (sp0.ctrl) release_strong_ctrl_seh(sp0.ctrl);
                }

                // RC6: strict post-edit timestamp requirement (removed +50ms tolerance!)
                if (c->paint_tick_ms < last_ed) continue;

                const int32_t num_lvls = read_mip_num_levels_seh(c->px);
                if (num_lvls <= 0) continue;

                // Inspect mip levels from coarsest -> finest, preferring smallest level with max(w,h) >= 128
                struct LvlCand { int32_t lvl; int32_t score; };
                std::vector<LvlCand> order;
                order.reserve(static_cast<size_t>(num_lvls));
                for (int32_t lv = 0; lv < num_lvls; ++lv) {
                    const int32_t lw = (canvas_w > 0) ? std::max(1, canvas_w >> lv) : 256;
                    const int32_t lh = (canvas_h > 0) ? std::max(1, canvas_h >> lv) : 256;
                    const int32_t mx = std::max(lw, lh);
                    // Priority 0: sweet spot 128..512px (prefer smallest); Priority 1: <128px (largest); Priority 2: >512px (smallest)
                    int32_t sc = 0;
                    if (mx >= 128 && mx <= 512) sc = mx;
                    else if (mx < 128)          sc = 10000 + (128 - mx);
                    else                        sc = 20000 + mx;
                    order.push_back(LvlCand{ lv, sc });
                }
                std::sort(order.begin(), order.end(), [](const LvlCand& a, const LvlCand& b) {
                    return a.score < b.score;
                });

                for (const auto& lc : order) {
                    BoostSharedPtr sp_lvl{ nullptr, nullptr };
                    if (!read_mip_level_sp_seh(ax->fn_get_mip_lvl, c->px, lc.lvl, sp_lvl) || !sp_lvl.ptr) {
                        if (sp_lvl.ctrl) release_strong_ctrl_seh(sp_lvl.ctrl);
                        continue;
                    }
                    StrongGuard lvl_guard{ sp_lvl.ctrl };

                    OffscreenMetaPod meta{};
                    // RC5: reject default_fill != 0 (null blk would falsely read transparent!)
                    if (!read_offscreen_meta_seh(sp_lvl.ptr, meta) ||
                        meta.bpc != 1 || !meta.unlocked || meta.default_fill != 0) {
                        continue;
                    }
                    const size_t total_tiles = static_cast<size_t>(meta.tiles_x) * static_cast<size_t>(meta.tiles_y);
                    if (total_tiles == 0u || total_tiles > 64u) continue;

                    // RC1/RC2: 100% of tiles across the ENTIRE canvas must be valid & clean!
                    std::vector<TileDirtyEntryPod> non_empty_tiles;
                    non_empty_tiles.reserve(total_tiles);
                    bool all_clean = true;
                    for (int32_t ty = 0; ty < meta.tiles_y && all_clean; ++ty) {
                        for (int32_t tx = 0; tx < meta.tiles_x; ++tx) {
                            const uint32_t idx = static_cast<uint32_t>(ty * meta.tiles_x + tx);
                            const uint8_t* te  = meta.te_beg + static_cast<size_t>(idx) * 0x48u;
                            bool clean = false, is_empty = false;
                            uint64_t sig = 0ULL;
                            uint32_t wgen = 0u;
                            if (!read_tile_clean_sig_seh(te, sp_lvl.ptr, clean, is_empty, sig, wgen) || !clean) {
                                all_clean = false;
                                break;
                            }
                            if (!is_empty) {
                                non_empty_tiles.push_back(TileDirtyEntryPod{ tx, ty, idx, wgen, sig, true });
                            }
                        }
                    }
                    if (!all_clean) {
                        ax->diag_prev_partial_reject.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    const int32_t cw = (canvas_w > 0) ? canvas_w : (meta.w << std::min<int32_t>(lc.lvl, 8));
                    const int32_t ch = (canvas_h > 0) ? canvas_h : (meta.h << std::min<int32_t>(lc.lvl, 8));
                    static constexpr int32_t kMaxPreviewDim = 256;
                    int32_t pw = cw;
                    int32_t ph = ch;
                    if (pw > kMaxPreviewDim || ph > kMaxPreviewDim) {
                        const double sc = std::min(
                            static_cast<double>(kMaxPreviewDim) / static_cast<double>(std::max(1, pw)),
                            static_cast<double>(kMaxPreviewDim) / static_cast<double>(std::max(1, ph))
                        );
                        pw = std::max<int32_t>(1, static_cast<int32_t>(static_cast<double>(pw) * sc + 0.5));
                        ph = std::max<int32_t>(1, static_cast<int32_t>(static_cast<double>(ph) * sc + 0.5));
                    }

                    // Fresh zero-initialized frame: valid empty tiles are guaranteed 0x00000000 (RC5)!
                    std::vector<uint8_t> frame_bgra(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4u, 0u);
                    bool read_all_ok = true;
                    if (!non_empty_tiles.empty()) {
                        const int32_t lock_rc[4] = { 0, 0, meta.w, meta.h };
                        std::vector<uint64_t> tmp_sigs(total_tiles, 0ULL);
                        const uint32_t synced = sync_tiles_to_preview_seh(
                            ax, sp_lvl.ptr, meta, non_empty_tiles.data(), non_empty_tiles.size(), lock_rc,
                            frame_bgra.data(), pw, ph, tmp_sigs.data(), tmp_sigs.size(),
                            qpc_freq, qpc_t0, budget_us
                        );
                        read_all_ok = (synced == non_empty_tiles.size());
                    }
                    if (!read_all_ok) {
                        ax->diag_prev_partial_reject.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    auto& lp = ax->live_previews[doc_id];
                    lp.w             = pw;
                    lp.h             = ph;
                    lp.canvas_w      = cw;
                    lp.canvas_h      = ch;
                    lp.has_live_sync = true;
                    lp.bgra          = frame_bgra;
                    lp.tile_sigs.clear();

                    ax->diag_prev_last_us.store(elapsed_us(), std::memory_order_relaxed);
                    ax->diag_prev_ok.fetch_add(1, std::memory_order_relaxed);
                    ax->diag_prev_tier1_ok.fetch_add(1, std::memory_order_relaxed);
                    ax->diag_prev_tiles.fetch_add(static_cast<uint32_t>(total_tiles), std::memory_order_relaxed);
                    out_frame.w        = pw;
                    out_frame.h        = ph;
                    out_frame.canvas_w = cw;
                    out_frame.canvas_h = ch;
                    out_frame.bgra     = std::move(frame_bgra);
                    return true;
                }
            }
        }

        // --------------------------------------------------------------------
        // TIER 2: Single-Shot Full-Canvas Direct Composite (<=256x256, 1 tile)
        // Handles zoomed-in editing, closed Navigator, layer toggles & cel flips!
        // --------------------------------------------------------------------
        probe_canvas_dims(main_s);
        probe_canvas_dims(nav_s);
        if ((canvas_w <= 0 || canvas_h <= 0)) {
            auto lit = ax->live_previews.find(doc_id);
            if (lit != ax->live_previews.end() && lit->second.canvas_w > 0 && lit->second.canvas_h > 0) {
                canvas_w = lit->second.canvas_w;
                canvas_h = lit->second.canvas_h;
            }
        }

        const uint64_t now_ms = GetTickCount64();
        const bool tier2_ready_syms =
            ax->preview_host_cbs.orig_composite_stack &&
            ax->fn_off_create && ax->fn_off_init_rgba &&
            ax->fn_layer_ren_ctor && ax->fn_layer_ren_dtor &&
            ax->fn_blk_ren_ctor && ax->fn_blk_ren_dtor &&
            lm_px && lm_ctrl &&
            canvas_w > 0 && canvas_h > 0;
        const bool tier2_cooldown = (now_ms < ax->tier2_cooldown_until_ms);
        const bool tier2_input_busy = is_input_button_down(ax, false);
        const bool tier2_unsafe = (ax->preview_host_cbs.is_composite_unsafe_now &&
                                   ax->preview_host_cbs.is_composite_unsafe_now());
        const bool can_tier2 = tier2_ready_syms && !tier2_cooldown && !tier2_input_busy && !tier2_unsafe;

        bool tier2_deferred = false;
        if (!can_tier2 && tier2_ready_syms) {
            tier2_deferred = true;
            uint32_t wait_ms = 160u;
            if (tier2_unsafe) wait_ms = 420u;
            if (tier2_cooldown) {
                const uint64_t rem = (ax->tier2_cooldown_until_ms - now_ms) + 25ULL;
                const uint32_t rem_u32 = static_cast<uint32_t>(std::min<uint64_t>(rem, 1600ULL));
                if (rem_u32 > wait_ms) wait_ms = rem_u32;
            }
            ax->last_prev_defer_ms = wait_ms;
        } else if (can_tier2 && has_unrendered_visible_3d_layer_seh(ax, root_layer)) {
            tier2_deferred = true;
            ax->last_prev_defer_ms = 200u;
        }

        if (can_tier2 && !tier2_deferred) {
            if (try_lock_weak_to_strong_seh(lm_ctrl)) {
                StrongGuard lm_guard{ lm_ctrl };
                BoostSharedPtr held_root_sp{ nullptr, nullptr };
                if (read_root_sp_from_lm_seh(lm_px, root_layer, held_root_sp)) {
                    StrongGuard root_guard{ held_root_sp.ctrl };

                    int32_t mip_k = 0;
                    while (mip_k < 8 && (std::max(1, canvas_w >> mip_k) > 256 || std::max(1, canvas_h >> mip_k) > 256)) {
                        ++mip_k;
                    }
                    const int32_t tw = std::max(1, canvas_w >> mip_k);
                    const int32_t th = std::max(1, canvas_h >> mip_k);
                    const double zoom_pct = 100.0 / static_cast<double>(1 << mip_k);

                    if (ensure_tier2_offscreen_seh(ax, tw, th)) {
                        struct ScopedIso {
                            void (*leave)() noexcept = nullptr;
                            ~ScopedIso() { if (leave) leave(); }
                        } iso_guard{};
                        if (ax->preview_host_cbs.enter_isolated_render_scope) {
                            ax->preview_host_cbs.enter_isolated_render_scope();
                            iso_guard.leave = ax->preview_host_cbs.leave_isolated_render_scope;
                        }

                        const bool comp_ok = run_tier2_direct_composite_seh(
                            ax, held_root_sp, ax->tier2_off_sp.ptr, tw, th, zoom_pct);

                        if (comp_ok) {
                            std::vector<uint8_t> frame_bgra(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u, 0u);
                            if (read_single_tile_offscreen_bgra_seh(ax, ax->tier2_off_sp.ptr, tw, th, frame_bgra.data())) {
                                const uint32_t us = elapsed_us();
                                if (us > 4000u) {
                                    ax->tier2_cooldown_until_ms = GetTickCount64() + 1500ULL;
                                }
                                auto& lp = ax->live_previews[doc_id];
                                lp.w             = tw;
                                lp.h             = th;
                                lp.canvas_w      = canvas_w;
                                lp.canvas_h      = canvas_h;
                                lp.has_live_sync = true;
                                lp.bgra          = frame_bgra;
                                lp.tile_sigs.clear();

                                ax->diag_prev_last_us.store(us, std::memory_order_relaxed);
                                ax->diag_prev_ok.fetch_add(1, std::memory_order_relaxed);
                                ax->diag_prev_tier2_ok.fetch_add(1, std::memory_order_relaxed);
                                ax->diag_prev_tiles.fetch_add(1u, std::memory_order_relaxed);
                                out_frame.w        = tw;
                                out_frame.h        = th;
                                out_frame.canvas_w = canvas_w;
                                out_frame.canvas_h = canvas_h;
                                out_frame.bgra     = std::move(frame_bgra);
                                return true;
                            }
                        }
                    }
                }
            }
        }

        ax->diag_prev_last_us.store(elapsed_us(), std::memory_order_relaxed);
        ax->diag_prev_fail.fetch_add(1, std::memory_order_relaxed);
        ax->diag_prev_fail_mask.fetch_or(tier2_deferred ? (1u << 1) : (1u << 4), std::memory_order_relaxed);
        return false;
    }

    static void seed_base_preview_from_clip_bg(AuxState* ax, const std::string& doc_id, const std::wstring& clip_path) noexcept {
        if (!ax || doc_id.empty() || clip_path.empty()) return;
        std::vector<uint8_t> png;
        if (!extract_canvas_preview_png_from_clip(clip_path, png)) return;
        PendingPreviewFrame pf{};
        int w = 0, h = 0, ow = 0, oh = 0;
        if (!decode_png_to_bgra_pixels(png.data(), png.size(), 256, 256, pf.bgra, w, h, ow, oh)) return;
        pf.w          = w;
        pf.h          = h;
        pf.canvas_w   = ow;
        pf.canvas_h   = oh;
        pf.base_epoch = ax->next_base_preview_epoch.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(ax->prev_mtx);
        ax->doc_base_previews[doc_id] = std::move(pf);
    }

    static bool decode_png_to_bgra_pixels(
        const uint8_t*        png_bytes,
        size_t                png_len,
        int                   max_w,
        int                   max_h,
        std::vector<uint8_t>& out_bgra,
        int&                  out_w,
        int&                  out_h,
        int&                  out_orig_w,
        int&                  out_orig_h
    ) noexcept {
        out_bgra.clear();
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
            if (FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) break;

            const UINT stride = static_cast<UINT>(tw) * 4u;
            const UINT buf_sz = stride * static_cast<UINT>(th);
            out_bgra.resize(buf_sz);
            if (FAILED(conv->CopyPixels(nullptr, stride, buf_sz, out_bgra.data()))) {
                out_bgra.clear();
                break;
            }
            out_w = tw;
            out_h = th;
            ok    = true;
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

    static bool encode_bgra_to_png_bytes(
        const uint8_t*        bgra,
        int32_t               w,
        int32_t               h,
        std::vector<uint8_t>& out_png
    ) noexcept {
        out_png.clear();
        if (!bgra || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;

        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool need_uninit = SUCCEEDED(hr_com);

        IWICImagingFactory*   factory = nullptr;
        IStream*              mem_stm = nullptr;
        IWICBitmapEncoder*    encoder = nullptr;
        IWICBitmapFrameEncode* frame  = nullptr;
        bool ok = false;

        do {
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_IWICImagingFactory, reinterpret_cast<void**>(&factory))) || !factory) break;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stm)) || !mem_stm) break;
            if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder) break;
            if (FAILED(encoder->Initialize(mem_stm, WICBitmapEncoderNoCache))) break;
            if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || !frame) break;
            if (FAILED(frame->Initialize(nullptr))) break;
            if (FAILED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) break;

            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            if (FAILED(frame->SetPixelFormat(&fmt))) break;

            const UINT stride = static_cast<UINT>(w) * 4u;
            const UINT buf_sz = stride * static_cast<UINT>(h);
            if (FAILED(frame->WritePixels(static_cast<UINT>(h), stride, buf_sz, const_cast<BYTE*>(bgra)))) break;
            if (FAILED(frame->Commit())) break;
            if (FAILED(encoder->Commit())) break;

            STATSTG stg{};
            if (FAILED(mem_stm->Stat(&stg, STATFLAG_NONAME))) break;
            const size_t sz = static_cast<size_t>(stg.cbSize.QuadPart);
            if (sz < 16u || sz > (32u << 20)) break;

            HGLOBAL hg = nullptr;
            if (FAILED(GetHGlobalFromStream(mem_stm, &hg)) || !hg) break;
            const void* ptr = GlobalLock(hg);
            if (!ptr) break;
            out_png.assign(reinterpret_cast<const uint8_t*>(ptr), reinterpret_cast<const uint8_t*>(ptr) + sz);
            GlobalUnlock(hg);
            ok = true;
        } while (false);

        if (frame)   frame->Release();
        if (encoder) encoder->Release();
        if (mem_stm) mem_stm->Release();
        if (factory) factory->Release();
        if (need_uninit) CoUninitialize();
        return ok;
    }

    static bool bgra_to_pbgra_dib(const uint8_t* bgra, int w, int h, HBITMAP& out_bmp) noexcept {
        out_bmp = nullptr;
        if (!bgra || w <= 0 || h <= 0) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = w;
        bmi.bmiHeader.biHeight      = -h;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            if (bmp) DeleteObject(bmp);
            return false;
        }
        auto* dst = reinterpret_cast<uint8_t*>(bits);
        const size_t npx = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < npx; ++i) {
            const uint8_t* s = bgra + i * 4u;
            uint8_t* d       = dst  + i * 4u;
            const uint32_t a = s[3];
            if (a == 255u) {
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255u;
            } else if (a == 0u) {
                d[0] = d[1] = d[2] = d[3] = 0u;
            } else {
                d[0] = static_cast<uint8_t>((static_cast<uint32_t>(s[0]) * a + 127u) / 255u);
                d[1] = static_cast<uint8_t>((static_cast<uint32_t>(s[1]) * a + 127u) / 255u);
                d[2] = static_cast<uint8_t>((static_cast<uint32_t>(s[2]) * a + 127u) / 255u);
                d[3] = static_cast<uint8_t>(a);
            }
        }
        out_bmp = bmp;
        return true;
    }

    // Legacy fallback: for pre-upgrade commits whose preview_hash is NULL, composite accumulated
    // WAL delta tiles onto the base checkpoint's CanvasPreview PNG so strokes show accurately!
    static bool synthesize_legacy_commit_preview_bgra(
        const HistoryJournalStore& store,
        const std::string&         doc_id,
        int64_t                    commit_id,
        int64_t                    checkpoint_id,
        int                        max_w,
        int                        max_h,
        std::vector<uint8_t>&      out_bgra,
        int&                       out_w,
        int&                       out_h,
        int&                       out_canvas_w,
        int&                       out_canvas_h
    ) {
        out_bgra.clear();
        out_w = out_h = out_canvas_w = out_canvas_h = 0;
        if (commit_id <= 0 || checkpoint_id <= 0) return false;

        const std::wstring cp_path = store.get_checkpoint_file_path(checkpoint_id);
        if (cp_path.empty()) return false;

        ClipPreviewLayout layout{};
        if (!extract_clip_preview_layout(cp_path, layout) || layout.preview_png.empty()) return false;

        int orig_w = 0, orig_h = 0;
        if (!decode_png_to_bgra_pixels(layout.preview_png.data(), layout.preview_png.size(),
                                       max_w, max_h, out_bgra, out_w, out_h, orig_w, orig_h)) {
            return false;
        }
        const int32_t cw = (layout.canvas_w > 0) ? layout.canvas_w : orig_w;
        const int32_t ch = (layout.canvas_h > 0) ? layout.canvas_h : orig_h;
        out_canvas_w = cw;
        out_canvas_h = ch;
        if (cw <= 0 || ch <= 0) return true;

        std::unordered_map<std::string, std::unordered_map<uint32_t, ClipTileOverride>> acc_tiles;
        if (!store.load_accumulated_commit_tiles(doc_id, commit_id, checkpoint_id, acc_tiles)) {
            return true;
        }

        for (const auto& ekv : acc_tiles) {
            LiveLayerExternalKey lk{};
            const bool is_live_key = parse_live_layer_external_key(ekv.first, lk);
            // RC8: NEVER paint mask tiles (live:*:m:* or LayerLayerMaskMipmap) as gray boxes over artwork!
            if (is_live_key && lk.is_mask) continue;

            ClipPreviewLayerGrid g{};
            auto git = layout.ext_grids.find(ekv.first);
            const bool found_in_layout = (git != layout.ext_grids.end());
            if (found_in_layout) {
                g = git->second;
            } else {
                g.off_w   = cw;
                g.off_h   = ch;
                g.tiles_x = std::max(1, (cw + 255) / 256);
                g.tiles_y = std::max(1, (ch + 255) / 256);
                if (is_live_key && lk.tiles_x > 0u && lk.tiles_y > 0u) {
                    g.tiles_x = static_cast<int32_t>(lk.tiles_x);
                    g.tiles_y = static_cast<int32_t>(lk.tiles_y);
                }
                g.visible = true;
                g.opacity = 256;
            }
            if (g.is_mask || !g.visible || g.opacity <= 0 || g.tiles_x <= 0) continue;

            for (const auto& tkv : ekv.second) {
                const auto& ov = tkv.second;
                if (ov.is_empty || ov.raw_pixels.empty() || ov.width == 0 || ov.height == 0) continue;
                const size_t npix = static_cast<size_t>(ov.width) * static_cast<size_t>(ov.height);
                const bool is_rgba = (ov.raw_pixels.size() >= npix * 5u);
                const bool is_mono = (!is_rgba && ov.raw_pixels.size() >= npix);
                // Unknown non-live 1-byte mono external IDs are almost certainly unmapped layer masks: skip!
                if (!is_rgba && (!is_mono || (!found_in_layout && !is_live_key))) continue;

                const int32_t tx = static_cast<int32_t>(ov.tile_index) % g.tiles_x;
                const int32_t ty = static_cast<int32_t>(ov.tile_index) / g.tiles_x;
                const int32_t cx0 = g.offset_x + tx * static_cast<int32_t>(ov.width);
                const int32_t cy0 = g.offset_y + ty * static_cast<int32_t>(ov.height);
                const int32_t cx1 = std::min<int32_t>(cw, cx0 + static_cast<int32_t>(ov.width));
                const int32_t cy1 = std::min<int32_t>(ch, cy0 + static_cast<int32_t>(ov.height));
                if (cx1 <= 0 || cy1 <= 0 || cx0 >= cw || cy0 >= ch) continue;

                const int32_t px0 = std::max<int32_t>(0, static_cast<int32_t>((static_cast<int64_t>(std::max<int32_t>(0, cx0)) * out_w) / cw));
                const int32_t py0 = std::max<int32_t>(0, static_cast<int32_t>((static_cast<int64_t>(std::max<int32_t>(0, cy0)) * out_h) / ch));
                const int32_t px1 = std::min<int32_t>(out_w, static_cast<int32_t>((static_cast<int64_t>(cx1) * out_w + cw - 1) / cw));
                const int32_t py1 = std::min<int32_t>(out_h, static_cast<int32_t>((static_cast<int64_t>(cy1) * out_h + ch - 1) / ch));

                const uint8_t* aplane = ov.raw_pixels.data();
                const uint8_t* bgrx   = is_rgba ? (ov.raw_pixels.data() + npix) : nullptr;
                const int32_t  tw_i   = static_cast<int32_t>(ov.width);
                const int32_t  th_i   = static_cast<int32_t>(ov.height);

                for (int32_t py = py0; py < py1; ++py) {
                    int32_t sy0 = static_cast<int32_t>((static_cast<int64_t>(py) * ch) / out_h) - cy0;
                    int32_t sy1 = static_cast<int32_t>((static_cast<int64_t>(py + 1) * ch + out_h - 1) / out_h) - cy0;
                    sy0 = std::max<int32_t>(0, sy0);
                    sy1 = std::min<int32_t>(th_i, sy1);
                    if (sy1 <= sy0) continue;
                    const int32_t step_y = std::max<int32_t>(1, (sy1 - sy0 + 3) / 4);

                    uint8_t* drow = out_bgra.data() + static_cast<size_t>(py) * static_cast<size_t>(out_w) * 4u;
                    for (int32_t px = px0; px < px1; ++px) {
                        int32_t sx0 = static_cast<int32_t>((static_cast<int64_t>(px) * cw) / out_w) - cx0;
                        int32_t sx1 = static_cast<int32_t>((static_cast<int64_t>(px + 1) * cw + out_w - 1) / out_w) - cx0;
                        sx0 = std::max<int32_t>(0, sx0);
                        sx1 = std::min<int32_t>(tw_i, sx1);
                        if (sx1 <= sx0) continue;
                        const int32_t step_x = std::max<int32_t>(1, (sx1 - sx0 + 3) / 4);

                        uint32_t sum_b = 0, sum_g = 0, sum_r = 0, sum_a = 0, cnt = 0;
                        for (int32_t sy = sy0; sy < sy1; sy += step_y) {
                            const size_t row_i = static_cast<size_t>(sy) * static_cast<size_t>(tw_i);
                            for (int32_t sx = sx0; sx < sx1; sx += step_x) {
                                const size_t pi = row_i + static_cast<size_t>(sx);
                                const uint32_t a = aplane[pi];
                                if (a > 0u) {
                                    if (bgrx) {
                                        const uint8_t* p = bgrx + pi * 4u;
                                        sum_b += static_cast<uint32_t>(p[0]) * a;
                                        sum_g += static_cast<uint32_t>(p[1]) * a;
                                        sum_r += static_cast<uint32_t>(p[2]) * a;
                                    } else {
                                        sum_b += 0x20u * a;
                                        sum_g += 0x20u * a;
                                        sum_r += 0x20u * a;
                                    }
                                    sum_a += a;
                                }
                                ++cnt;
                            }
                        }
                        if (cnt == 0u || sum_a == 0u) continue;
                        uint32_t sa = (sum_a + (cnt >> 1)) / cnt;
                        sa = (sa * static_cast<uint32_t>(g.opacity) + 128u) >> 8;
                        if (sa == 0u) continue;
                        if (sa > 255u) sa = 255u;
                        const uint32_t sb = (sum_b + (sum_a >> 1)) / sum_a;
                        const uint32_t sg = (sum_g + (sum_a >> 1)) / sum_a;
                        const uint32_t sr = (sum_r + (sum_a >> 1)) / sum_a;

                        uint8_t* dp = drow + static_cast<size_t>(px) * 4u;
                        const uint32_t da = dp[3];
                        const uint32_t inv_sa = 255u - sa;
                        const uint32_t out_a = sa + ((da * inv_sa + 127u) / 255u);
                        if (out_a == 0u) {
                            dp[0] = dp[1] = dp[2] = dp[3] = 0u;
                        } else {
                            const uint32_t da_w = (da * inv_sa + 127u) / 255u;
                            dp[0] = static_cast<uint8_t>((sb * sa + static_cast<uint32_t>(dp[0]) * da_w + (out_a >> 1)) / out_a);
                            dp[1] = static_cast<uint8_t>((sg * sa + static_cast<uint32_t>(dp[1]) * da_w + (out_a >> 1)) / out_a);
                            dp[2] = static_cast<uint8_t>((sr * sa + static_cast<uint32_t>(dp[2]) * da_w + (out_a >> 1)) / out_a);
                            dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
                        }
                    }
                }
            }
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Native CSP Dockable Time-Travel History Browser (100% Double-Buffered)
    // Zero Win32 LISTBOX or bright OS scrollbars; embeds cleanly inside CSP's
    // native PWDockWindow (or frameless CSP-styled floating fallback).
    // ------------------------------------------------------------------------
    struct PreviewCacheEntry {
        std::string          doc_id;
        int64_t              commit_id      = 0;
        int64_t              checkpoint_id  = 0;
        HBITMAP              bmp            = nullptr;
        int                  w              = 0;
        int                  h              = 0;
        int                  orig_w         = 0;
        int                  orig_h         = 0;
        HistoryPreviewSource source         = HistoryPreviewSource::None;
        uint64_t             lru_seq        = 0;
        uint64_t             retry_after_ms = 0;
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
        HWND                             preview_hwnd      = nullptr;
        int                              preview_snap_idx  = -1;
        uint64_t                         preview_lru_seq   = 0;
        std::vector<PreviewCacheEntry>   preview_cache;
        uint64_t                         last_seen_mut_seq = 0;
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

    static const PreviewCacheEntry* get_or_load_preview(
        BrowserState*              st,
        const std::string&         doc_id,
        const HistorySnapshotItem& snap
    ) noexcept {
        if (!st || !st->engine || (snap.commit_id <= 0 && snap.checkpoint_id <= 0)) return nullptr;
        const uint64_t now_ms = GetTickCount64();
        for (size_t i = 0; i < st->preview_cache.size(); ++i) {
            auto& e = st->preview_cache[i];
            if (e.commit_id == snap.commit_id && e.checkpoint_id == snap.checkpoint_id && e.doc_id == doc_id) {
                if (e.bmp != nullptr || now_ms < e.retry_after_ms) {
                    e.lru_seq = ++st->preview_lru_seq;
                    return &e;
                }
                // Retry previously failed load once cooldown expires (e.g., checkpoint finished writing!)
                st->preview_cache.erase(st->preview_cache.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
        // Evict least-recently-used entry if cache exceeds 48 thumbnails
        if (st->preview_cache.size() >= 48u) {
            size_t lru_i = 0;
            for (size_t i = 1; i < st->preview_cache.size(); ++i) {
                if (st->preview_cache[i].lru_seq < st->preview_cache[lru_i].lru_seq) lru_i = i;
            }
            if (st->preview_cache[lru_i].bmp) DeleteObject(st->preview_cache[lru_i].bmp);
            st->preview_cache.erase(st->preview_cache.begin() + static_cast<ptrdiff_t>(lru_i));
        }

        PreviewCacheEntry entry{};
        entry.doc_id        = doc_id;
        entry.commit_id     = snap.commit_id;
        entry.checkpoint_id = snap.checkpoint_id;
        entry.lru_seq       = ++st->preview_lru_seq;

        std::vector<uint8_t> png;
        int32_t canvas_w = 0, canvas_h = 0;
        HistoryPreviewSource src = HistoryPreviewSource::None;
        if (st->engine->store_.get_snapshot_preview_png(
                snap.commit_id, snap.checkpoint_id, png, &canvas_w, &canvas_h, &src)) {
            int ow = 0, oh = 0;
            if (decode_png_to_pbgra_dib(png.data(), png.size(), 248, 172,
                                        entry.bmp, entry.w, entry.h, ow, oh)) {
                entry.orig_w = (canvas_w > 0) ? canvas_w : ow;
                entry.orig_h = (canvas_h > 0) ? canvas_h : oh;
                entry.source = src;
            }
        } else if (snap.commit_id > 0 && snap.checkpoint_id > 0) {
            // Legacy commit without stored preview_hash: synthesize base checkpoint + delta tiles!
            std::vector<uint8_t> bgra;
            int sw = 0, sh = 0, cw = 0, ch = 0;
            if (synthesize_legacy_commit_preview_bgra(
                    st->engine->store_, doc_id, snap.commit_id, snap.checkpoint_id,
                    248, 172, bgra, sw, sh, cw, ch)) {
                if (bgra_to_pbgra_dib(bgra.data(), sw, sh, entry.bmp)) {
                    entry.w      = sw;
                    entry.h      = sh;
                    entry.orig_w = cw;
                    entry.orig_h = ch;
                    entry.source = HistoryPreviewSource::SynthesizedDelta;
                }
            }
        }

        if (!entry.bmp) {
            // Never poison cache permanently on a transient miss; retry after 1.5s
            entry.retry_after_ms = now_ms + 1500ULL;
        }
        st->preview_cache.push_back(std::move(entry));
        return &st->preview_cache.back();
    }

    static void hide_snapshot_preview(BrowserState* st) noexcept {
        if (!st) return;
        st->preview_snap_idx = -1;
        if (st->preview_hwnd && IsWindow(st->preview_hwnd) && IsWindowVisible(st->preview_hwnd)) {
            ShowWindow(st->preview_hwnd, SW_HIDE);
        }
    }

    static LRESULT CALLBACK preview_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return preview_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT preview_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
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
                const std::string doc_id =
                    (st->sel_doc >= 0 && static_cast<size_t>(st->sel_doc) < st->docs.size())
                        ? st->docs[static_cast<size_t>(st->sel_doc)].doc_id
                        : std::string();
                const PreviewCacheEntry* ce = get_or_load_preview(st, doc_id, s);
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

                std::wstring sub2;
                if (is_pre_crash) {
                    sub2 = L"Last saved snapshot right before CSP crashed";
                } else if (ce && ce->source == HistoryPreviewSource::LiveSnapshot) {
                    sub2 = s.is_checkpoint
                        ? L"Auto checkpoint canvas snapshot"
                        : (L"Live canvas snapshot  \x00B7  +" + std::to_wstring(s.dirty_tiles) + L" changed tiles");
                } else if (ce && ce->source == HistoryPreviewSource::SynthesizedDelta) {
                    sub2 = L"Reconstructed preview  \x00B7  +" + std::to_wstring(s.dirty_tiles) + L" delta tiles";
                } else if (s.is_checkpoint) {
                    sub2 = L"Full .clip checkpoint canvas preview";
                } else {
                    sub2 = L"Base checkpoint preview  \x00B7  +" + std::to_wstring(s.dirty_tiles) + L" delta tiles";
                }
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
        const std::string doc_id =
            (st->sel_doc >= 0 && static_cast<size_t>(st->sel_doc) < st->docs.size())
                ? st->docs[static_cast<size_t>(st->sel_doc)].doc_id
                : std::string();
        get_or_load_preview(st, doc_id, st->snaps[static_cast<size_t>(snap_idx)]);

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

    static std::wstring make_unique_recovered_clip_path(
        const std::wstring& dir,
        const std::wstring& stem,
        const wchar_t*      tag,
        int64_t             epoch_sec
    ) {
        const std::wstring prefix = dir + L"\\" + stem + L"_" + tag + L"_" + std::to_wstring(epoch_sec);
        std::wstring cand = prefix + L".clip";
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
        for (int n = 2; n <= 99; ++n) {
            cand = prefix + L"_" + std::to_wstring(n) + L".clip";
            if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
        }
        return prefix + L"_" + std::to_wstring(static_cast<unsigned long long>(GetTickCount64())) + L".clip";
    }

    static void browser_export_selected(HWND hwnd, BrowserState* st) {
        if (!st || !st->engine) return;
        if (st->sel_doc < 0 || static_cast<size_t>(st->sel_doc) >= st->docs.size() ||
            st->sel_snap < 0 || static_cast<size_t>(st->sel_snap) >= st->snaps.size()) {
            return;
        }
        const auto doc  = st->docs[static_cast<size_t>(st->sel_doc)];
        const auto snap = st->snaps[static_cast<size_t>(st->sel_snap)];
        const std::wstring base = recovered_copy_stem(doc.display_name);
        const std::wstring out_p = make_unique_recovered_clip_path(st->engine->store_.recovered_dir(), base, L"restored", snap.created_epoch);
        std::string err;
        ClipSpliceStats sp_stats{};
        if (st->engine->store_.reconstruct_snapshot_to_clip(
                doc.doc_id, snap.commit_id, snap.checkpoint_id, out_p, err,
                nullptr, nullptr, true, false, nullptr, &sp_stats)) {
            if (sp_stats.dup_main_ids_repaired || sp_stats.layer_fks_repaired || sp_stats.elem_scheme_synced || sp_stats.relink_rollbacks) {
                bug_report::record_event(
                    bug_report::EvtSrc::Diag,
                    "History restore repaired: doc=%s cid=%lld cp=%lld (dup=%u fk=%u es=%u roll=%u)",
                    doc.doc_id.c_str(),
                    static_cast<long long>(snap.commit_id),
                    static_cast<long long>(snap.checkpoint_id),
                    sp_stats.dup_main_ids_repaired, sp_stats.layer_fks_repaired, sp_stats.elem_scheme_synced, sp_stats.relink_rollbacks);
            }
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
            bug_report::record_event(
                bug_report::EvtSrc::Diag,
                "History restore failed: doc=%s cid=%lld cp=%lld err=%s (dup=%u fk=%u es=%u bpp=%u blk=%u)",
                doc.doc_id.c_str(),
                static_cast<long long>(snap.commit_id),
                static_cast<long long>(snap.checkpoint_id),
                err.empty() ? "unknown" : err.c_str(),
                sp_stats.dup_main_ids_repaired, sp_stats.layer_fks_repaired, sp_stats.elem_scheme_synced,
                sp_stats.bpp_repaired, sp_stats.blksize_patched);
            st->toast_text = L"Snapshot restore failed";
            InvalidateRect(hwnd, nullptr, FALSE);

            CspModalDialogDesc dlg{};
            dlg.title   = L"Time-Travel History";
            dlg.heading = L"Snapshot Restore Failed";
            dlg.body    = err.empty() ? L"Failed to reconstruct verified .clip snapshot." : utf8_to_wide(err);
            dlg.icon    = CspDialogIcon::Error;
            dlg.btn1    = L"OK";
            show_csp_modal_dialog(hwnd, st->theme, dlg);
        }
    }

    static LRESULT CALLBACK browser_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return browser_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT browser_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kTopBarH = 38;
        static constexpr int kSubHdrH = 24;
        static constexpr int kDocRowH = 44;
        static constexpr int kSnpRowH = 36;
        static constexpr int kSbW     = 9;
        static constexpr int kFootH   = 52;
        static constexpr UINT_PTR kTimerPreviewHover    = 701;
        static constexpr UINT_PTR kTimerBrowserLiveSync = 702;

        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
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

        // Hold Space to Scroll: documents and snapshots panes pan independently; the hover preview hides.
        if (PanelSpacePan::wants(hwnd, msg)) {
            const Layout L = calc_layout();
            auto max_of = [](int total_h, const RECT& r) {
                return std::max(0, total_h - std::max(1, static_cast<int>(r.bottom - r.top)));
            };
            PanRegion regs[2]{};
            regs[0].viewport = { L.rc_docs.left,  L.rc_docs.top,  L.rc_docs_sb.left,  L.rc_docs.bottom };
            regs[0].pos_y    = &st->scroll_doc;
            regs[0].max_y    = max_of(static_cast<int>(st->docs.size()) * kDocRowH, L.rc_docs);
            regs[1].viewport = { L.rc_snaps.left, L.rc_snaps.top, L.rc_snaps_sb.left, L.rc_snaps.bottom };
            regs[1].pos_y    = &st->scroll_snap;
            regs[1].max_y    = max_of(st->total_rows_h, L.rc_snaps);
            PanHost host{};
            host.regions    = regs;
            host.count      = 2;
            host.ctx        = st;
            host.suppressed = (st->drag_sb_pane != -1);
            host.on_begin   = [](void* c, HWND h, int) noexcept {
                KillTimer(h, kTimerPreviewHover);
                hide_snapshot_preview(static_cast<BrowserState*>(c));
            };
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_CREATE:
                browser_reload_docs(st);
                st->last_seen_mut_seq = st->engine ? st->engine->store_mutation_seq() : 0ULL;
                SetTimer(hwnd, kTimerBrowserLiveSync, 1500, nullptr);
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
                if (wp == kTimerBrowserLiveSync) {
                    if (st->engine && IsWindowVisible(hwnd) && st->drag_sb_pane == -1) {
                        const uint64_t seq = st->engine->store_mutation_seq();
                        if (seq != st->last_seen_mut_seq) {
                            st->last_seen_mut_seq = seq;
                            browser_reload_docs(st);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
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
                const bool over_interactive =
                    (st->hover_btn != -1 || st->hover_doc != -1 || st->hover_snap != -1 ||
                     st->hover_sb != -1 || st->drag_sb_pane != -1);
                LRESULT cur_res = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res, over_interactive ? csp_hand_cursor() : csp_arrow_cursor())) {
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
                    sync_hosted_hover_cursor(hwnd, nb != -1 || nd != -1 || ns != -1 || nsb != -1);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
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
                KillTimer(hwnd, kTimerBrowserLiveSync);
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
    ActiveDocument active_doc_; // guarded by state_mtx_, changed only through set_active_document_locked()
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
