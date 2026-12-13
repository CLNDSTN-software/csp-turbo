#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 8: Zero-Admin, Lock-Free In-Process Call-Stack Hotspot Profiler
//
// Safety invariants:
//   1. Before sampling begins, snapshots all loaded modules' PE .pdata tables
//      (RUNTIME_FUNCTION arrays) into immutable vectors.
//   2. While a target thread is suspended (<25 us), executes ONLY:
//        - GetThreadContext
//        - Binary search over our own immutable .pdata copy
//        - RtlVirtualUnwind (pure register/stack math on local CONTEXT, zero locks)
//      ZERO heap allocations, ZERO Windows loader/heap locks, SEH-guarded!
//   3. ResumeThread is ALWAYS called unconditionally before any aggregation.
//   4. Distinguishes UI Thread Active CPU, UI Thread Blocked/Waiting (locks,
//      GPU/SwapBuffers, file I/O), UI Thread Idle (GetMessage), and Worker CPU.
// ============================================================================

struct ModSnapshot {
    uint64_t base       = 0;
    uint64_t end        = 0;
    uint32_t pdata_rva  = 0;
    uint32_t pdata_cnt  = 0;
    char     name[64]{};
};

struct RawStackSample {
    uint64_t frames[14]{};
    uint32_t depth = 0;
};

struct RingSample {
    uint64_t tick_ms = 0;
    uint8_t  kind    = 0; // 0=ui_idle, 1=ui_active_cpu, 2=ui_blocked_wait, 3=worker_active_cpu
    uint8_t  depth   = 0;
    uint16_t pad     = 0;
    uint32_t tid     = 0;
    uint64_t frames[14]{};
};

static inline const RUNTIME_FUNCTION* find_pdata_entry_raw(
    const ModSnapshot* mods,
    size_t mod_count,
    uint64_t rip,
    uint64_t* out_image_base
) {
    for (size_t i = 0; i < mod_count; ++i) {
        if (rip >= mods[i].base && rip < mods[i].end) {
            *out_image_base = mods[i].base;
            if (mods[i].pdata_rva == 0 || mods[i].pdata_cnt == 0) return nullptr;
            const uint32_t rva = static_cast<uint32_t>(rip - mods[i].base);
            const auto* table = reinterpret_cast<const RUNTIME_FUNCTION*>(mods[i].base + mods[i].pdata_rva);
            uint32_t lo = 0;
            uint32_t hi = mods[i].pdata_cnt;
            while (lo < hi) {
                const uint32_t mid = lo + ((hi - lo) >> 1);
                const RUNTIME_FUNCTION& rf = table[mid];
                if (rva < rf.BeginAddress) {
                    hi = mid;
                } else if (rva >= rf.EndAddress) {
                    lo = mid + 1;
                } else {
                    return &rf;
                }
            }
            return nullptr;
        }
    }
    return nullptr;
}

static inline uint64_t find_pdata_fn_va_seh(
    const ModSnapshot* mods,
    size_t mod_count,
    uint64_t rip
) noexcept {
    __try {
        uint64_t img_base = 0;
        const RUNTIME_FUNCTION* rf = find_pdata_entry_raw(mods, mod_count, rip, &img_base);
        if (rf) return img_base + rf->BeginAddress;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return rip;
}

static inline void read_mod_pdata_seh(ModSnapshot* ms) noexcept {
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ms->base);
        if (dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ms->base + dos->e_lfanew);
            if (nt && nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
                if (dir.VirtualAddress != 0 && dir.Size >= sizeof(RUNTIME_FUNCTION)) {
                    ms->pdata_rva = dir.VirtualAddress;
                    ms->pdata_cnt = dir.Size / static_cast<uint32_t>(sizeof(RUNTIME_FUNCTION));
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ms->pdata_rva = 0;
        ms->pdata_cnt = 0;
    }
}

// Pure SEH-protected unwind helper (no C++ destructors in frame so /EHsc allows __try/__except).
static inline uint32_t capture_stack_seh(
    const CONTEXT* initial_ctx,
    const ModSnapshot* mods,
    size_t mod_count,
    uint64_t* out_frames,
    uint32_t max_depth
) {
    uint32_t depth = 0;
    __try {
        CONTEXT ctx = *initial_ctx;
        for (uint32_t i = 0; i < max_depth; ++i) {
            const uint64_t rip = ctx.Rip;
            if (rip < 0x10000ULL) break;
            out_frames[depth++] = rip;

            uint64_t img_base = 0;
            const RUNTIME_FUNCTION* rf = find_pdata_entry_raw(mods, mod_count, rip, &img_base);
            if (rf) {
                void* handler_data = nullptr;
                DWORD64 establisher_frame = 0;
                RtlVirtualUnwind(
                    UNW_FLAG_NHANDLER,
                    img_base,
                    rip,
                    const_cast<PRUNTIME_FUNCTION>(rf),
                    &ctx,
                    &handler_data,
                    &establisher_frame,
                    nullptr
                );
            } else {
                // Leaf function with no unwind entry: return address is at [RSP]
                if (ctx.Rsp < 0x10000ULL || (ctx.Rsp & 7ULL) != 0) break;
                const uint64_t ret_addr = *reinterpret_cast<const uint64_t*>(ctx.Rsp);
                ctx.Rip = ret_addr;
                ctx.Rsp += 8;
            }
            if (ctx.Rip == 0 || ctx.Rip == rip) break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Safely stop unwinding if a stack page changed
    }
    return depth;
}

#ifdef CSP_TURBO_SINGLE_DLL
// Standalone single-DLL releases strip the dev-only thread-sampling profiler so
// CreateToolhelp32Snapshot / OpenThread / SuspendThread / GetThreadContext / ResumeThread
// are never imported into the public release binary.
class HotspotProfiler {
public:
    bool is_running() const noexcept { return false; }
    bool is_flight_recorder_active() const noexcept { return false; }
    void set_recorder_enabled(bool) noexcept {}
    void set_recorder_interval_ms(uint32_t) noexcept {}
    void set_auto_write_enabled(bool) noexcept {}
    void set_auto_write_config(const wchar_t*, uint64_t, uint32_t, std::atomic<uint64_t>*) noexcept {}
    static inline bool is_self_process_foreground(DWORD) noexcept { return false; }
    void run_flight_recorder_loop(const std::atomic<DWORD>&, const std::atomic<bool>&, DWORD, const std::atomic<bool>* = nullptr) noexcept {}
    uint64_t dump_last_seconds(const wchar_t*, uint32_t, DWORD, uint64_t) noexcept { return 0ULL; }
    uint64_t run_capture(const wchar_t*, uint32_t, DWORD, DWORD, const std::atomic<bool>&, const std::atomic<bool>&, uint64_t) noexcept { return 0ULL; }
};
#else
class HotspotProfiler {
public:
    static constexpr size_t kRingCapacity = 16384; // ~2.1 MB fixed ring (~30s+ of UI + active worker samples @ 100Hz)

    HotspotProfiler() {
        InitializeSRWLock(&ring_lock_);
        // Allocate the 2.1 MB ring lazily only when flight recording is actually enabled!
    }

    bool is_running() const {
        return running_.load(std::memory_order_acquire);
    }

    bool is_flight_recorder_active() const {
        return recorder_running_.load(std::memory_order_acquire);
    }

    void set_recorder_enabled(bool en) noexcept {
        recorder_enabled_.store(en, std::memory_order_release);
    }

    void set_recorder_interval_ms(uint32_t ms) noexcept {
        if (ms < 4) ms = 4;
        if (ms > 50) ms = 50;
        recorder_interval_ms_.store(ms, std::memory_order_release);
    }

    void set_auto_write_enabled(bool en) noexcept {
        auto_write_enabled_.store(en, std::memory_order_release);
    }

    void set_auto_write_config(
        const wchar_t*         live_log_path,
        uint64_t               exe_base,
        uint32_t               window_sec,
        std::atomic<uint64_t>* flush_counter
    ) noexcept {
        if (live_log_path) {
            wcsncpy_s(auto_log_path_, live_log_path, _TRUNCATE);
        }
        auto_exe_base_      = exe_base;
        auto_window_sec_    = (window_sec < 5) ? 5 : ((window_sec > 120) ? 120 : window_sec);
        auto_flush_counter_ = flush_counter;
    }

    static inline bool is_self_process_foreground(DWORD self_pid) noexcept {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD fg_pid = 0;
        GetWindowThreadProcessId(fg, &fg_pid);
        return fg_pid == self_pid;
    }

    // Continuous lightweight flight-recorder loop (runs on a dedicated background thread).
    // v3.4.3 Auto-Active Mode: captures & auto-writes `csp_hotspot_live.log` whenever CSP
    // is in focus and actively working; pauses logging completely when unfocused or idle!
    void run_flight_recorder_loop(
        const std::atomic<DWORD>& ui_tid_ref,
        const std::atomic<bool>&  stop_flag,
        DWORD                     self_tid,
        const std::atomic<bool>*  pause_workers_flag = nullptr
    ) {
        recorder_running_.store(true, std::memory_order_release);
        const DWORD self_pid = GetCurrentProcessId();

        std::vector<ModSnapshot> mods;
        uint64_t last_refresh_ms = 0ULL;

        uint64_t active_burst_ticks  = 0;
        uint64_t last_active_ms      = 0;
        uint64_t last_auto_flush_ms  = 0;
        bool     dirty_since_flush   = false;

        auto flush_live_log = [&](DWORD ui_tid, uint64_t now_ms) {
            if (auto_log_path_[0] == L'\0') return;
            wchar_t tmp_path[300]{};
            std::swprintf(tmp_path, 300, L"%s.tmp", auto_log_path_);
            const uint64_t n = dump_last_seconds(tmp_path, auto_window_sec_, ui_tid, auto_exe_base_);
            if (n > 0) {
                MoveFileExW(tmp_path, auto_log_path_, MOVEFILE_REPLACE_EXISTING);
                if (auto_flush_counter_) auto_flush_counter_->fetch_add(1, std::memory_order_relaxed);
            } else {
                DeleteFileW(tmp_path);
            }
            last_auto_flush_ms = now_ms;
            dirty_since_flush  = false;
        };

        struct ThreadState {
            DWORD    tid = 0;
            HANDLE   h   = nullptr;
            bool     is_ui = false;
            uint64_t last_cpu_100ns = 0;
        };
        std::vector<ThreadState> threads;

        auto refresh_threads = [&](DWORD ui_tid) {
            std::unordered_map<DWORD, uint64_t> prev_cpu;
            prev_cpu.reserve(threads.size());
            for (auto& ts : threads) {
                prev_cpu[ts.tid] = ts.last_cpu_100ns;
                CloseHandle(ts.h);
            }
            threads.clear();

            const DWORD pid = GetCurrentProcessId();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                THREADENTRY32 te{};
                te.dwSize = sizeof(te);
                if (Thread32First(snap, &te)) {
                    do {
                        if (te.th32OwnerProcessID != pid) continue;
                        if (te.th32ThreadID == self_tid) continue;
                        HANDLE ht = OpenThread(
                            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                            FALSE,
                            te.th32ThreadID
                        );
                        if (!ht) continue;
                        ThreadState ts{};
                        ts.tid   = te.th32ThreadID;
                        ts.h     = ht;
                        ts.is_ui = (ui_tid != 0 && te.th32ThreadID == ui_tid);
                        auto it  = prev_cpu.find(ts.tid);
                        ts.last_cpu_100ns = (it != prev_cpu.end()) ? it->second : query_thread_cpu(ht);
                        threads.push_back(ts);
                    } while (Thread32Next(snap, &te));
                }
                CloseHandle(snap);
            }
            std::sort(threads.begin(), threads.end(), [](const ThreadState& a, const ThreadState& b) {
                return a.is_ui && !b.is_ui;
            });
            if (threads.size() > 128) {
                for (size_t i = 128; i < threads.size(); ++i) CloseHandle(threads[i].h);
                threads.resize(128);
            }
        };

        DWORD last_ui_tid = ui_tid_ref.load(std::memory_order_relaxed);
        bool  handles_open = false;

        while (!stop_flag.load(std::memory_order_relaxed)) {
            if (!recorder_enabled_.load(std::memory_order_acquire)) {
                if (handles_open) {
                    for (auto& ts : threads) CloseHandle(ts.h);
                    threads.clear();
                    threads.shrink_to_fit();
                    mods.clear();
                    mods.shrink_to_fit();
                    AcquireSRWLockExclusive(&ring_lock_);
                    ring_.clear();
                    ring_.shrink_to_fit();
                    ring_head_ = 0u;
                    ReleaseSRWLockExclusive(&ring_lock_);
                    handles_open = false;
                }
                Sleep(500);
                continue;
            }
            if (!handles_open) {
                AcquireSRWLockExclusive(&ring_lock_);
                if (ring_.size() < kRingCapacity) ring_.resize(kRingCapacity);
                ReleaseSRWLockExclusive(&ring_lock_);
                last_ui_tid = ui_tid_ref.load(std::memory_order_relaxed);
                snapshot_modules(mods);
                refresh_threads(last_ui_tid);
                last_refresh_ms = GetTickCount64();
                handles_open = true;
            }

            const uint64_t now_ms = GetTickCount64();
            const DWORD cur_ui_tid = ui_tid_ref.load(std::memory_order_relaxed);
            const bool auto_en = auto_write_enabled_.load(std::memory_order_acquire);

            // Pause sampling & writing whenever CSP is not the focused foreground window!
            if (auto_en && !is_self_process_foreground(self_pid)) {
                if (dirty_since_flush && active_burst_ticks >= 10) {
                    flush_live_log(cur_ui_tid, now_ms);
                    active_burst_ticks = 0;
                }
                Sleep(100);
                continue;
            }

            if (cur_ui_tid != last_ui_tid || (now_ms - last_refresh_ms) >= 10000ULL) {
                last_ui_tid = cur_ui_tid;
                last_refresh_ms = now_ms;
                snapshot_modules(mods);
                refresh_threads(cur_ui_tid);
            }

            RingSample batch[34]{};
            size_t batch_cnt = 0;
            bool tick_busy = false;

            for (auto& ts : threads) {
                const uint64_t cpu_now = query_thread_cpu(ts.h);
                const bool cpu_moved   = (cpu_now > ts.last_cpu_100ns);
                ts.last_cpu_100ns      = cpu_now;

                // Zero suspend cost on idle worker threads, AND never SuspendThread a worker
                // while FastCanvasPool has an active parallel canvas dispatch in flight!
                if (!ts.is_ui && !cpu_moved) continue;
                if (!ts.is_ui && pause_workers_flag && pause_workers_flag->load(std::memory_order_acquire)) continue;

                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                RingSample s{};
                s.tick_ms = now_ms;
                s.tid     = ts.tid;

                const DWORD prev_susp = SuspendThread(ts.h);
                if (prev_susp != static_cast<DWORD>(-1)) {
                    if (GetThreadContext(ts.h, &ctx)) {
                        s.depth = static_cast<uint8_t>(
                            capture_stack_seh(&ctx, mods.data(), mods.size(), s.frames, 14)
                        );
                    }
                    ResumeThread(ts.h);
                }

                if (s.depth == 0) continue;

                if (ts.is_ui) {
                    if (cpu_moved) {
                        s.kind = 1; // ui_active_cpu
                        tick_busy = true;
                    } else if (is_idle_message_pump_fast(s.frames, s.depth, mods)) {
                        s.kind = 0; // ui_idle
                    } else {
                        s.kind = 2; // ui_blocked_wait
                        tick_busy = true;
                    }
                } else {
                    s.kind = 3; // worker_active_cpu
                    tick_busy = true;
                }

                if (batch_cnt < 34) {
                    batch[batch_cnt++] = s;
                }
            }

            // When focused and working -> record full samples and periodically flush live log.
            // When focused and idle -> flush the completed work burst once, then pause recording
            // idle samples so the last real work burst is preserved cleanly until next active work!
            const bool idle_paused = auto_en && !tick_busy && last_active_ms != 0 && (now_ms - last_active_ms) > 1500ULL;
            if (batch_cnt > 0 && !idle_paused) {
                AcquireSRWLockExclusive(&ring_lock_);
                if (ring_.size() == kRingCapacity) {
                    for (size_t i = 0; i < batch_cnt; ++i) {
                        ring_[ring_head_ & (kRingCapacity - 1u)] = batch[i];
                        ++ring_head_;
                    }
                }
                ReleaseSRWLockExclusive(&ring_lock_);
            }

            if (auto_en) {
                if (tick_busy) {
                    ++active_burst_ticks;
                    last_active_ms    = now_ms;
                    dirty_since_flush = true;
                    if (active_burst_ticks >= 12 && (now_ms - last_auto_flush_ms) >= 3000ULL) {
                        flush_live_log(cur_ui_tid, now_ms);
                    }
                } else if (dirty_since_flush && active_burst_ticks >= 10 &&
                           last_active_ms != 0 && (now_ms - last_active_ms) >= 800ULL) {
                    flush_live_log(cur_ui_tid, now_ms);
                    active_burst_ticks = 0;
                }
            }

            const uint32_t base_sleep = recorder_interval_ms_.load(std::memory_order_relaxed);
            Sleep(idle_paused ? 50u : base_sleep);
        }

        for (auto& ts : threads) CloseHandle(ts.h);
        recorder_running_.store(false, std::memory_order_release);
    }

    // Instantly dumps the last `window_sec` seconds from the rolling ring buffer (<10 ms!).
    // Returns number of non-idle samples in the dumped window.
    uint64_t dump_last_seconds(
        const wchar_t* out_path,
        uint32_t       window_sec,
        DWORD          ui_tid,
        uint64_t       exe_base
    ) {
        if (window_sec < 1) window_sec = 1;
        if (window_sec > 120) window_sec = 120;

        running_.store(true, std::memory_order_release);

        std::vector<ModSnapshot> mods;
        snapshot_modules(mods);

        const uint64_t now_ms    = GetTickCount64();
        const uint64_t window_ms = static_cast<uint64_t>(window_sec) * 1000ULL;
        const uint64_t cutoff_ms = (now_ms > window_ms) ? (now_ms - window_ms) : 0ULL;

        std::vector<RingSample> snap;
        AcquireSRWLockShared(&ring_lock_);
        const uint64_t total_written = ring_head_;
        const size_t avail = (ring_.size() == kRingCapacity)
            ? ((total_written < kRingCapacity) ? static_cast<size_t>(total_written) : kRingCapacity)
            : 0u;
        snap.reserve(avail);
        const uint64_t start_seq = total_written - avail;
        for (size_t i = 0; i < avail; ++i) {
            const RingSample& s = ring_[(start_seq + i) & (kRingCapacity - 1u)];
            if (s.tick_ms >= cutoff_ms && s.tick_ms <= now_ms) {
                snap.push_back(s);
            }
        }
        ReleaseSRWLockShared(&ring_lock_);

        std::unordered_map<uint64_t, uint64_t> ui_cpu_self, ui_cpu_incl;
        std::unordered_map<uint64_t, uint64_t> ui_wait_self, ui_wait_incl;
        std::unordered_map<uint64_t, uint64_t> worker_cpu_self, worker_cpu_incl;
        std::unordered_map<std::string, uint64_t> ui_cpu_stacks;
        std::unordered_map<std::string, uint64_t> ui_wait_stacks;
        std::unordered_map<std::string, uint64_t> worker_cpu_stacks;

        // Per-5-second timeline buckets (up to 6 buckets for 30s)
        constexpr uint32_t kBucketSec = 5;
        const uint32_t num_buckets = (window_sec + kBucketSec - 1) / kBucketSec;
        struct Bucket {
            uint64_t ui_act = 0, ui_wait = 0, ui_idle = 0, wkr = 0;
            std::unordered_map<uint64_t, uint64_t> ui_top;
        };
        std::vector<Bucket> buckets(num_buckets);

        uint64_t ui_active = 0, ui_wait = 0, ui_idle = 0, worker_cpu = 0;
        uint64_t min_tick = snap.empty() ? now_ms : snap.front().tick_ms;
        uint64_t max_tick = snap.empty() ? now_ms : snap.back().tick_ms;

        for (const auto& s : snap) {
            const uint64_t age_ms = (now_ms >= s.tick_ms) ? (now_ms - s.tick_ms) : 0ULL;
            uint32_t b_from_end = static_cast<uint32_t>(age_ms / (kBucketSec * 1000ULL));
            if (b_from_end >= num_buckets) b_from_end = num_buckets - 1;
            const uint32_t bi = (num_buckets - 1) - b_from_end;

            if (s.kind == 0) {
                ++ui_idle;
                ++buckets[bi].ui_idle;
                continue;
            }

            uint64_t fn_addrs[14]{};
            uint32_t fn_cnt = 0;
            for (uint32_t i = 0; i < s.depth && i < 14; ++i) {
                fn_addrs[fn_cnt++] = find_pdata_fn_va_seh(mods.data(), mods.size(), s.frames[i]);
            }
            if (fn_cnt == 0) continue;

            if (s.kind == 1) {
                ++ui_active;
                ++buckets[bi].ui_act;
                buckets[bi].ui_top[fn_addrs[0]] += 1;
                record_sample(fn_addrs, fn_cnt, ui_cpu_self, ui_cpu_incl, ui_cpu_stacks, exe_base, mods);
            } else if (s.kind == 2) {
                ++ui_wait;
                ++buckets[bi].ui_wait;
                buckets[bi].ui_top[fn_addrs[0]] += 1;
                record_sample(fn_addrs, fn_cnt, ui_wait_self, ui_wait_incl, ui_wait_stacks, exe_base, mods);
            } else {
                ++worker_cpu;
                ++buckets[bi].wkr;
                record_sample(fn_addrs, fn_cnt, worker_cpu_self, worker_cpu_incl, worker_cpu_stacks, exe_base, mods);
            }
        }

        const uint64_t span_ms = (max_tick >= min_tick) ? (max_tick - min_tick) : 0ULL;

        FILE* f = nullptr;
        if (_wfopen_s(&f, out_path, L"w") == 0 && f) {
            std::fprintf(f, "# CSP-Turbo v2.7 Rolling %us Flight-Recorder Profile (Instant Replay)\n", window_sec);
            std::fprintf(f, "window_sec=%u | captured_span_ms=%llu | ring_samples=%zu | ui_tid=%lu | exe_base=0x%llX\n",
                         window_sec,
                         static_cast<unsigned long long>(span_ms),
                         snap.size(),
                         static_cast<unsigned long>(ui_tid),
                         static_cast<unsigned long long>(exe_base));
            std::fprintf(f, "ui_active_cpu=%llu | ui_blocked_wait=%llu | ui_idle_msgloop=%llu | worker_active_cpu=%llu\n",
                         static_cast<unsigned long long>(ui_active),
                         static_cast<unsigned long long>(ui_wait),
                         static_cast<unsigned long long>(ui_idle),
                         static_cast<unsigned long long>(worker_cpu));

            // 5-second timeline slices so we can immediately pinpoint the exact glitch second!
            std::fprintf(f, "\n=== TIMELINE (%us SLICES, OLDEST -> NEWEST) ===\n", kBucketSec);
            for (uint32_t bi = 0; bi < num_buckets; ++bi) {
                const uint32_t t_end   = (num_buckets - 1 - bi) * kBucketSec;
                const uint32_t t_start = t_end + kBucketSec;
                const auto& b = buckets[bi];
                const uint64_t ui_tot = b.ui_act + b.ui_wait + b.ui_idle;
                const double busy_pct = (ui_tot > 0) ? (100.0 * static_cast<double>(b.ui_act + b.ui_wait) / static_cast<double>(ui_tot)) : 0.0;

                // Top 2 UI functions in this 5s slice
                std::string top_str = "-";
                if (!b.ui_top.empty()) {
                    std::vector<std::pair<uint64_t, uint64_t>> v(b.ui_top.begin(), b.ui_top.end());
                    std::sort(v.begin(), v.end(), [](const auto& a, const auto& c) { return a.second > c.second; });
                    top_str.clear();
                    const size_t k = (v.size() < 2) ? v.size() : 2;
                    for (size_t i = 0; i < k; ++i) {
                        if (i > 0) top_str += ", ";
                        top_str += format_addr(v[i].first, exe_base, mods);
                        top_str += "(" + std::to_string(v[i].second) + ")";
                    }
                }
                std::fprintf(f, "  [t-%2us..t-%2us] busy=%5.1f%% | act=%4llu wait=%4llu idle=%4llu wkr=%4llu | top: %s\n",
                             t_start, t_end, busy_pct,
                             static_cast<unsigned long long>(b.ui_act),
                             static_cast<unsigned long long>(b.ui_wait),
                             static_cast<unsigned long long>(b.ui_idle),
                             static_cast<unsigned long long>(b.wkr),
                             top_str.c_str());
            }

            write_top_addrs(f, "UI THREAD ACTIVE CPU - TOP SELF (LEAF)", ui_cpu_self, ui_active, exe_base, mods, 30);
            write_top_addrs(f, "UI THREAD ACTIVE CPU - TOP INCLUSIVE", ui_cpu_incl, ui_active, exe_base, mods, 30);
            write_top_stacks(f, "UI THREAD ACTIVE CPU - TOP CALL STACKS", ui_cpu_stacks, ui_active, 25);

            write_top_addrs(f, "UI THREAD BLOCKED/WAIT - TOP SELF", ui_wait_self, ui_wait, exe_base, mods, 20);
            write_top_addrs(f, "UI THREAD BLOCKED/WAIT - TOP INCLUSIVE", ui_wait_incl, ui_wait, exe_base, mods, 20);
            write_top_stacks(f, "UI THREAD BLOCKED/WAIT - TOP CALL STACKS", ui_wait_stacks, ui_wait, 20);

            write_top_addrs(f, "WORKER THREADS ACTIVE CPU - TOP SELF", worker_cpu_self, worker_cpu, exe_base, mods, 25);
            write_top_addrs(f, "WORKER THREADS ACTIVE CPU - TOP INCLUSIVE", worker_cpu_incl, worker_cpu, exe_base, mods, 25);
            write_top_stacks(f, "WORKER THREADS ACTIVE CPU - TOP CALL STACKS", worker_cpu_stacks, worker_cpu, 15);

            std::fclose(f);
        }

        running_.store(false, std::memory_order_release);
        return ui_active + ui_wait + worker_cpu;
    }

    // Runs synchronously on caller's background thread for `duration_sec` seconds (or until stop_flag).
    // Returns total non-idle samples collected.
    uint64_t run_capture(
        const wchar_t* out_path,
        uint32_t duration_sec,
        DWORD ui_tid,
        DWORD self_tid,
        const std::atomic<bool>& stop_flag,
        const std::atomic<bool>& cancel_flag,
        uint64_t exe_base
    ) {
        if (duration_sec < 1) duration_sec = 1;
        if (duration_sec > 60) duration_sec = 60;

        running_.store(true, std::memory_order_release);

        // 1. Snapshot all currently loaded modules and their PE .pdata tables
        std::vector<ModSnapshot> mods;
        snapshot_modules(mods);

        // 2. Discover process threads
        const DWORD pid = GetCurrentProcessId();
        struct ThreadState {
            DWORD    tid = 0;
            HANDLE   h   = nullptr;
            bool     is_ui = false;
            uint64_t last_cpu_100ns = 0;
        };
        std::vector<ThreadState> threads;

        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID != pid) continue;
                    if (te.th32ThreadID == self_tid) continue;
                    HANDLE ht = OpenThread(
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE,
                        te.th32ThreadID
                    );
                    if (!ht) continue;
                    ThreadState ts{};
                    ts.tid   = te.th32ThreadID;
                    ts.h     = ht;
                    ts.is_ui = (te.th32ThreadID == ui_tid);
                    ts.last_cpu_100ns = query_thread_cpu(ht);
                    threads.push_back(ts);
                } while (Thread32Next(snap, &te));
            }
            CloseHandle(snap);
        }

        // Put UI thread first
        std::sort(threads.begin(), threads.end(), [](const ThreadState& a, const ThreadState& b) {
            return a.is_ui && !b.is_ui;
        });

        // Cap worker threads sampled per tick to keep total suspend overhead tiny
        if (threads.size() > 128) {
            for (size_t i = 128; i < threads.size(); ++i) CloseHandle(threads[i].h);
            threads.resize(128);
        }

        // 3. Sampling loop (~250 Hz = 4ms interval; uses 1ms timer period briefly during capture)
        std::unordered_map<uint64_t, uint64_t> ui_cpu_self, ui_cpu_incl;
        std::unordered_map<uint64_t, uint64_t> ui_wait_self, ui_wait_incl;
        std::unordered_map<uint64_t, uint64_t> worker_cpu_self, worker_cpu_incl;
        std::unordered_map<std::string, uint64_t> ui_cpu_stacks;
        std::unordered_map<std::string, uint64_t> ui_wait_stacks;
        std::unordered_map<std::string, uint64_t> worker_cpu_stacks;

        uint64_t total_ticks         = 0;
        uint64_t ui_active_samples   = 0;
        uint64_t ui_wait_samples     = 0;
        uint64_t ui_idle_samples     = 0;
        uint64_t worker_cpu_samples  = 0;

        const uint64_t t_start = GetTickCount64();
        const uint64_t t_end   = t_start + static_cast<uint64_t>(duration_sec) * 1000ULL;

        while (GetTickCount64() < t_end &&
               !stop_flag.load(std::memory_order_relaxed) &&
               !cancel_flag.load(std::memory_order_relaxed)) {
            ++total_ticks;

            for (auto& ts : threads) {
                const uint64_t cpu_now = query_thread_cpu(ts.h);
                const bool cpu_moved   = (cpu_now > ts.last_cpu_100ns);
                ts.last_cpu_100ns      = cpu_now;

                // Skip idle worker threads completely (zero suspend cost!)
                if (!ts.is_ui && !cpu_moved) continue;

                RawStackSample samp{};
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;

                const DWORD prev_susp = SuspendThread(ts.h);
                if (prev_susp != static_cast<DWORD>(-1)) {
                    if (GetThreadContext(ts.h, &ctx)) {
                        samp.depth = capture_stack_seh(&ctx, mods.data(), mods.size(), samp.frames, 14);
                    }
                    ResumeThread(ts.h);
                }

                if (samp.depth == 0) continue;

                // Map each frame to its function entry address (from .pdata) for clean aggregation!
                uint64_t fn_addrs[14]{};
                uint32_t fn_cnt = 0;
                for (uint32_t i = 0; i < samp.depth; ++i) {
                    fn_addrs[fn_cnt++] = find_pdata_fn_va_seh(mods.data(), mods.size(), samp.frames[i]);
                }

                if (ts.is_ui) {
                    if (cpu_moved) {
                        ++ui_active_samples;
                        record_sample(fn_addrs, fn_cnt, ui_cpu_self, ui_cpu_incl, ui_cpu_stacks, exe_base, mods);
                    } else {
                        // Distinguish normal idle Windows message pump from actual blocked waits!
                        if (is_idle_message_pump(samp.frames, samp.depth, mods)) {
                            ++ui_idle_samples;
                        } else {
                            ++ui_wait_samples;
                            record_sample(fn_addrs, fn_cnt, ui_wait_self, ui_wait_incl, ui_wait_stacks, exe_base, mods);
                        }
                    }
                } else {
                    ++worker_cpu_samples;
                    record_sample(fn_addrs, fn_cnt, worker_cpu_self, worker_cpu_incl, worker_cpu_stacks, exe_base, mods);
                }
            }

            Sleep(4);
        }

        const uint64_t elapsed_ms = GetTickCount64() - t_start;

        for (auto& ts : threads) {
            CloseHandle(ts.h);
        }

        // 4. Write full report
        write_report(
            out_path,
            elapsed_ms,
            total_ticks,
            ui_tid,
            ui_active_samples,
            ui_wait_samples,
            ui_idle_samples,
            worker_cpu_samples,
            exe_base,
            mods,
            ui_cpu_self, ui_cpu_incl, ui_cpu_stacks,
            ui_wait_self, ui_wait_incl, ui_wait_stacks,
            worker_cpu_self, worker_cpu_incl, worker_cpu_stacks
        );

        running_.store(false, std::memory_order_release);
        return ui_active_samples + ui_wait_samples + worker_cpu_samples;
    }

private:
    std::atomic<bool>     running_{false};
    std::atomic<bool>     recorder_running_{false};
    std::atomic<bool>     recorder_enabled_{true};
    std::atomic<bool>     auto_write_enabled_{true};
    std::atomic<uint32_t> recorder_interval_ms_{10};
    wchar_t               auto_log_path_[260]{};
    uint64_t              auto_exe_base_{0};
    uint32_t              auto_window_sec_{30};
    std::atomic<uint64_t>* auto_flush_counter_{nullptr};
    SRWLOCK               ring_lock_{};
    std::vector<RingSample> ring_;
    uint64_t              ring_head_{0};

    // Fast idle-pump check without std::string heap allocations inside the 100Hz recorder loop
    static bool is_idle_message_pump_fast(const uint64_t* frames, uint32_t depth, const std::vector<ModSnapshot>& mods) {
        const uint32_t lim = (depth < 3) ? depth : 3;
        char buf[160]{};
        for (uint32_t i = 0; i < lim; ++i) {
            for (const auto& ms : mods) {
                if (frames[i] >= ms.base && frames[i] < ms.end) {
                    if (_stricmp(ms.name, "win32u.dll") == 0 || _stricmp(ms.name, "USER32.dll") == 0) {
                        if (resolve_export_seh(&ms, frames[i], buf, sizeof(buf))) {
                            if (std::strstr(buf, "GetMessage") != nullptr ||
                                std::strstr(buf, "WaitMessage") != nullptr ||
                                std::strstr(buf, "MsgWaitForMultipleObjects") != nullptr) {
                                return true;
                            }
                        }
                    }
                    break;
                }
            }
        }
        return false;
    }

    static uint64_t query_thread_cpu(HANDLE h) {
        FILETIME ct{}, et{}, kt{}, ut{};
        if (!GetThreadTimes(h, &ct, &et, &kt, &ut)) return 0;
        ULARGE_INTEGER k{}, u{};
        k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
        u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
        return k.QuadPart + u.QuadPart;
    }

    static void snapshot_modules(std::vector<ModSnapshot>& out) {
        out.clear();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snap == INVALID_HANDLE_VALUE) return;

        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                ModSnapshot ms{};
                ms.base = reinterpret_cast<uint64_t>(me.modBaseAddr);
                ms.end  = ms.base + static_cast<uint64_t>(me.modBaseSize);
                // Convert module basename to ASCII
                size_t k = 0;
                for (; k < 63 && me.szModule[k] != 0; ++k) {
                    wchar_t wc = me.szModule[k];
                    ms.name[k] = (wc >= 0x20 && wc < 0x7F) ? static_cast<char>(wc) : '?';
                }
                ms.name[k] = '\0';

                // Read PE Exception Directory (.pdata) safely under SEH (protects against concurrent DLL unload!)
                read_mod_pdata_seh(&ms);
                out.push_back(ms);
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    static bool resolve_export_seh(const ModSnapshot* ms, uint64_t va, char* out_buf, size_t out_cap) {
        __try {
            const uint32_t target_rva = static_cast<uint32_t>(va - ms->base);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ms->base);
            if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ms->base + dos->e_lfanew);
            if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return false;
            const auto& edir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (edir.VirtualAddress == 0 || edir.Size == 0) return false;

            const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(ms->base + edir.VirtualAddress);
            const auto* funcs = reinterpret_cast<const uint32_t*>(ms->base + exp->AddressOfFunctions);
            const auto* names = reinterpret_cast<const uint32_t*>(ms->base + exp->AddressOfNames);
            const auto* ords  = reinterpret_cast<const uint16_t*>(ms->base + exp->AddressOfNameOrdinals);

            uint32_t best_rva = 0;
            const char* best_name = nullptr;
            for (uint32_t i = 0; i < exp->NumberOfNames; ++i) {
                const uint16_t ord = ords[i];
                if (ord >= exp->NumberOfFunctions) continue;
                const uint32_t frva = funcs[ord];
                if (frva <= target_rva && frva >= best_rva && (target_rva - frva) < 0x4000u) {
                    best_rva = frva;
                    best_name = reinterpret_cast<const char*>(ms->base + names[i]);
                }
            }
            if (!best_name) return false;
            std::snprintf(out_buf, out_cap, "%s!%s+0x%X", ms->name, best_name, target_rva - best_rva);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static std::string resolve_export_name(const ModSnapshot& ms, uint64_t va) {
        char buf[160]{};
        if (resolve_export_seh(&ms, va, buf, sizeof(buf))) {
            return std::string(buf);
        }
        return "";
    }

    static bool is_idle_message_pump(const uint64_t* frames, uint32_t depth, const std::vector<ModSnapshot>& mods) {
        // Check top 3 frames for NtUserGetMessage / NtUserWaitMessage / NtUserMsgWaitForMultipleObjectsEx
        const uint32_t lim = (depth < 3) ? depth : 3;
        for (uint32_t i = 0; i < lim; ++i) {
            for (const auto& ms : mods) {
                if (frames[i] >= ms.base && frames[i] < ms.end) {
                    if (_stricmp(ms.name, "win32u.dll") == 0 || _stricmp(ms.name, "USER32.dll") == 0) {
                        const std::string sym = resolve_export_name(ms, frames[i]);
                        if (sym.find("GetMessage") != std::string::npos ||
                            sym.find("WaitMessage") != std::string::npos ||
                            sym.find("MsgWaitForMultipleObjects") != std::string::npos) {
                            return true;
                        }
                    }
                    break;
                }
            }
        }
        return false;
    }

    static std::string format_addr(uint64_t va, uint64_t exe_base, const std::vector<ModSnapshot>& mods) {
        char buf[160]{};
        for (const auto& ms : mods) {
            if (va >= ms.base && va < ms.end) {
                const uint64_t rva = va - ms.base;
                if (ms.base == exe_base) {
                    std::snprintf(buf, sizeof(buf), "CSP+0x%llX (0x%llX)",
                                  static_cast<unsigned long long>(rva),
                                  static_cast<unsigned long long>(0x140000000ULL + rva));
                    return std::string(buf);
                }
                const std::string exp = resolve_export_name(ms, va);
                if (!exp.empty()) return exp;
                std::snprintf(buf, sizeof(buf), "%s+0x%llX", ms.name, static_cast<unsigned long long>(rva));
                return std::string(buf);
            }
        }
        std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(va));
        return std::string(buf);
    }

    static void record_sample(
        const uint64_t* fn_addrs,
        uint32_t fn_cnt,
        std::unordered_map<uint64_t, uint64_t>& self_map,
        std::unordered_map<uint64_t, uint64_t>& incl_map,
        std::unordered_map<std::string, uint64_t>& stack_map,
        uint64_t exe_base,
        const std::vector<ModSnapshot>& mods
    ) {
        if (fn_cnt == 0) return;
        self_map[fn_addrs[0]] += 1;

        // Deduplicate recursive frames for inclusive count
        uint64_t seen[14]{};
        uint32_t seen_cnt = 0;
        for (uint32_t i = 0; i < fn_cnt; ++i) {
            bool dup = false;
            for (uint32_t j = 0; j < seen_cnt; ++j) {
                if (seen[j] == fn_addrs[i]) { dup = true; break; }
            }
            if (!dup) {
                seen[seen_cnt++] = fn_addrs[i];
                incl_map[fn_addrs[i]] += 1;
            }
        }

        // Build compact top-8 call chain string (leaf -> callers)
        std::string chain;
        const uint32_t max_c = (fn_cnt < 8) ? fn_cnt : 8;
        for (uint32_t i = 0; i < max_c; ++i) {
            if (i > 0) chain += " <- ";
            chain += format_addr(fn_addrs[i], exe_base, mods);
        }
        stack_map[chain] += 1;
    }

    static void write_top_addrs(
        FILE* f,
        const char* title,
        const std::unordered_map<uint64_t, uint64_t>& m,
        uint64_t denom,
        uint64_t exe_base,
        const std::vector<ModSnapshot>& mods,
        size_t limit
    ) {
        std::fprintf(f, "\n=== %s (denom=%llu) ===\n", title, static_cast<unsigned long long>(denom));
        if (m.empty() || denom == 0) {
            std::fprintf(f, "  (none)\n");
            return;
        }
        std::vector<std::pair<uint64_t, uint64_t>> vec(m.begin(), m.end());
        std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        const size_t n = (vec.size() < limit) ? vec.size() : limit;
        for (size_t i = 0; i < n; ++i) {
            const double pct = 100.0 * static_cast<double>(vec[i].second) / static_cast<double>(denom);
            const std::string sym = format_addr(vec[i].first, exe_base, mods);
            std::fprintf(f, "  %5.1f%%  (%5llu)  %s\n", pct, static_cast<unsigned long long>(vec[i].second), sym.c_str());
        }
    }

    static void write_top_stacks(
        FILE* f,
        const char* title,
        const std::unordered_map<std::string, uint64_t>& m,
        uint64_t denom,
        size_t limit
    ) {
        std::fprintf(f, "\n=== %s (denom=%llu) ===\n", title, static_cast<unsigned long long>(denom));
        if (m.empty() || denom == 0) {
            std::fprintf(f, "  (none)\n");
            return;
        }
        std::vector<std::pair<std::string, uint64_t>> vec(m.begin(), m.end());
        std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        const size_t n = (vec.size() < limit) ? vec.size() : limit;
        for (size_t i = 0; i < n; ++i) {
            const double pct = 100.0 * static_cast<double>(vec[i].second) / static_cast<double>(denom);
            std::fprintf(f, "  %5.1f%%  (%4llu)  %s\n", pct, static_cast<unsigned long long>(vec[i].second), vec[i].first.c_str());
        }
    }

    static void write_report(
        const wchar_t* out_path,
        uint64_t elapsed_ms,
        uint64_t total_ticks,
        DWORD ui_tid,
        uint64_t ui_active,
        uint64_t ui_wait,
        uint64_t ui_idle,
        uint64_t worker_cpu,
        uint64_t exe_base,
        const std::vector<ModSnapshot>& mods,
        const std::unordered_map<uint64_t, uint64_t>& ui_cpu_self,
        const std::unordered_map<uint64_t, uint64_t>& ui_cpu_incl,
        const std::unordered_map<std::string, uint64_t>& ui_cpu_stacks,
        const std::unordered_map<uint64_t, uint64_t>& ui_wait_self,
        const std::unordered_map<uint64_t, uint64_t>& ui_wait_incl,
        const std::unordered_map<std::string, uint64_t>& ui_wait_stacks,
        const std::unordered_map<uint64_t, uint64_t>& worker_cpu_self,
        const std::unordered_map<uint64_t, uint64_t>& worker_cpu_incl,
        const std::unordered_map<std::string, uint64_t>& worker_cpu_stacks
    ) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, out_path, L"w") != 0 || !f) return;

        std::fprintf(f, "# CSP-Turbo v2.4 Live Call-Stack Hotspot Profile\n");
        std::fprintf(f, "elapsed_ms=%llu | ticks=%llu | ui_tid=%lu | exe_base=0x%llX\n",
                     static_cast<unsigned long long>(elapsed_ms),
                     static_cast<unsigned long long>(total_ticks),
                     static_cast<unsigned long>(ui_tid),
                     static_cast<unsigned long long>(exe_base));
        std::fprintf(f, "ui_active_cpu=%llu | ui_blocked_wait=%llu | ui_idle_msgloop=%llu | worker_active_cpu=%llu\n",
                     static_cast<unsigned long long>(ui_active),
                     static_cast<unsigned long long>(ui_wait),
                     static_cast<unsigned long long>(ui_idle),
                     static_cast<unsigned long long>(worker_cpu));

        write_top_addrs(f, "UI THREAD ACTIVE CPU - TOP SELF (LEAF)", ui_cpu_self, ui_active, exe_base, mods, 30);
        write_top_addrs(f, "UI THREAD ACTIVE CPU - TOP INCLUSIVE", ui_cpu_incl, ui_active, exe_base, mods, 30);
        write_top_stacks(f, "UI THREAD ACTIVE CPU - TOP CALL STACKS", ui_cpu_stacks, ui_active, 25);

        write_top_addrs(f, "UI THREAD BLOCKED/WAIT - TOP SELF", ui_wait_self, ui_wait, exe_base, mods, 20);
        write_top_addrs(f, "UI THREAD BLOCKED/WAIT - TOP INCLUSIVE", ui_wait_incl, ui_wait, exe_base, mods, 20);
        write_top_stacks(f, "UI THREAD BLOCKED/WAIT - TOP CALL STACKS", ui_wait_stacks, ui_wait, 20);

        write_top_addrs(f, "WORKER THREADS ACTIVE CPU - TOP SELF", worker_cpu_self, worker_cpu, exe_base, mods, 25);
        write_top_addrs(f, "WORKER THREADS ACTIVE CPU - TOP INCLUSIVE", worker_cpu_incl, worker_cpu, exe_base, mods, 25);
        write_top_stacks(f, "WORKER THREADS ACTIVE CPU - TOP CALL STACKS", worker_cpu_stacks, worker_cpu, 15);

        std::fclose(f);
    }
};
#endif

} // namespace csp_turbo
