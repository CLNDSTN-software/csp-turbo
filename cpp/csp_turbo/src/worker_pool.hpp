#pragma once

#include "pw_block_render.hpp"
#include "crash_shield.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <intrin.h>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// Hardware topology helpers (v3.7.6): detect physical cores (avoids SMT oversubscription)
// and L3 cache size (keeps 26MB+ frames hot in 3D V-Cache instead of evicting via NT-stream!).
inline uint32_t detect_physical_core_count() noexcept {
    static std::atomic<uint32_t> s_cached{0};
    uint32_t v = s_cached.load(std::memory_order_acquire);
    if (v != 0) return v;

    uint32_t cores = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len > 0 && len <= 1024u * 1024u) {
        std::vector<uint8_t> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            DWORD off = 0;
            while (off + 8u <= len) {
                const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
                if (info->Size < 8u || off + info->Size > len) break;
                if (info->Relationship == RelationProcessorCore) ++cores;
                off += info->Size;
            }
        }
    }
    if (cores == 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        cores = (si.dwNumberOfProcessors >= 2) ? (si.dwNumberOfProcessors / 2u) : 1u;
    }
    if (cores < 1u) cores = 1u;
    s_cached.store(cores, std::memory_order_release);
    return cores;
}

inline size_t detect_l3_cache_bytes() noexcept {
    static std::atomic<size_t> s_cached{0};
    size_t v = s_cached.load(std::memory_order_acquire);
    if (v != 0) return v;

    size_t max_l3 = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    if (len > 0 && len <= 1024u * 1024u) {
        std::vector<uint8_t> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationCache,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            DWORD off = 0;
            while (off + 8u <= len) {
                const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
                if (info->Size < 8u || off + info->Size > len) break;
                if (info->Relationship == RelationCache && info->Cache.Level == 3) {
                    if (info->Cache.CacheSize > max_l3) {
                        max_l3 = static_cast<size_t>(info->Cache.CacheSize);
                    }
                }
                off += info->Size;
            }
        }
    }
    if (max_l3 == 0) max_l3 = 16ULL * 1024ULL * 1024ULL; // safe modern fallback
    s_cached.store(max_l3, std::memory_order_release);
    return max_l3;
}

inline bool should_use_nt_stream_for_frame(size_t frame_bytes, size_t l3_bytes) noexcept {
    if (frame_bytes == 0) return false;
    if (l3_bytes == 0) return frame_bytes >= (16ULL * 1024ULL * 1024ULL);
    // Keep staging buffers that fit comfortably in L3 (<= 2/3 of L3, e.g. 64 MB on 96 MB 7800X3D)
    // in normal cached memory so the immediately following BitBlt reads hot L3 instead of cold DRAM!
    return frame_bytes > ((l3_bytes * 2ULL) / 3ULL);
}

// Set on any thread currently executing inside ParallelForPool so nested ParallelFor calls
// and PWBlockRender tiles run inline with zero thread-pool oversubscription!
inline thread_local bool g_in_parallel_for = false;

// ============================================================================
// ENGINE 14: Lock-Free Work-Stealing ParallelForPool (replaces ConcRT 0x1432E4170)
// Eliminates MSVC CONCRT140::_StructuredTaskCollection::_RunAndWait chore heap
// allocations, WaitForSingleObjectEx kernel stalls, ETW tracing, and 16-24 thread
// CriticalSection convoying during timeline scrubbing & canvas recompositing!
// ============================================================================
using ParallelForInvokeFn = void(__fastcall*)(void* payload, int32_t idx);

class ParallelForPool {
public:
    static constexpr uint32_t kMaxWorkers = 11; // + calling thread = up to 12 threads

    ParallelForPool() = default;
    ~ParallelForPool() { shutdown(); }

    void init(uint32_t total_threads) {
        if (initialized_.load(std::memory_order_acquire)) return;
        if (total_threads < 2) total_threads = 2;
        uint32_t want = total_threads - 1;
        if (want > kMaxWorkers) want = kMaxWorkers;

        stop_.store(false, std::memory_order_relaxed);
        generation_.store(0, std::memory_order_relaxed);

        uint32_t created = 0;
        for (uint32_t i = 0; i < want; ++i) {
            args_[created].pool = this;
            args_[created].worker_idx = created;
            HANDLE ht = CreateThread(nullptr, 0, &worker_entry, &args_[created], 0, nullptr);
            if (ht) {
                threads_[created] = ht;
                ++created;
            }
        }
        worker_count_ = created;
        initialized_.store(created > 0, std::memory_order_release);
    }

    void shutdown() {
        if (!initialized_.exchange(false, std::memory_order_seq_cst)) return;
        while (busy_.load(std::memory_order_seq_cst)) {
            Sleep(1);
        }
        stop_.store(true, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
        WakeByAddressAll(&generation_);
        for (uint32_t i = 0; i < worker_count_; ++i) {
            if (threads_[i]) {
                WaitForSingleObject(threads_[i], INFINITE);
                CloseHandle(threads_[i]);
                threads_[i] = nullptr;
            }
        }
        worker_count_ = 0;
    }

    // Returns true if executed in parallel across workers; false if run inline.
    bool dispatch(int32_t count, ParallelForInvokeFn invoke, void* payload, uint32_t max_threads) {
        if (count <= 0 || !invoke) return false;
        if (count == 1 || max_threads <= 1 || g_in_parallel_for ||
            !initialized_.load(std::memory_order_acquire)) {
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }

        // Non-blocking try-acquire: if another thread already owns the pool, run inline cleanly.
        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }
        // Dekker seq_cst re-check against concurrent shutdown() so workers can never break on stop_ mid-dispatch.
        if (!initialized_.load(std::memory_order_seq_cst) || stop_.load(std::memory_order_acquire) || worker_count_ == 0) {
            busy_.store(false, std::memory_order_release);
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }

        // v3.5.16 CRITICAL DEADLOCK FIX:
        // ALWAYS dispatch across ALL `worker_count_` workers (`job_lanes_ = worker_count_ + 1`,
        // `remaining_ = worker_count_`) so EVERY worker checks in on EVERY generation before
        // `dispatch()` returns! Extra workers when `count < total_lanes` immediately see
        // `idx >= cnt` in `drain_work()` (~15ns) and check in. Previously, setting `job_lanes_`
        // smaller than `worker_count_ + 1` let an un-waited worker wake late on the previous
        // generation, see the next job's larger `job_lanes_`, decrement `remaining_` TWICE,
        // and underflow `remaining_` to 0xFFFFFFFF -> permanent UI freeze in WaitOnAddress!
        (void)max_threads;
        const uint32_t all_lanes = worker_count_ + 1;

        job_count_   = count;
        job_invoke_  = invoke;
        job_payload_ = payload;
        job_lanes_   = all_lanes;
        next_idx_.store(0, std::memory_order_relaxed);
        remaining_.store(worker_count_, std::memory_order_relaxed);

        // Wake workers
        generation_.fetch_add(1, std::memory_order_release);
        WakeByAddressAll(&generation_);

        // Calling thread steals work alongside workers (SEH + C++ exception safe)!
        const bool prev = g_in_parallel_for;
        g_in_parallel_for = true;
        drain_work_seh();
        g_in_parallel_for = prev;

        // Wait for ALL workers to check in (signed > 0 guard + 100% barrier before next gen!)
        // v3.5.33: Longer user-mode spin (2000 pauses ~30-50us) avoids WaitOnAddress kernel sleep
        // on fast parallel jobs while preserving 100% Gen-0 ABI layout compatibility!
        uint32_t rem = remaining_.load(std::memory_order_acquire);
        for (int spin = 0; static_cast<int32_t>(rem) > 0 && spin < 2000; ++spin) {
            _mm_pause();
            rem = remaining_.load(std::memory_order_acquire);
        }
        while (static_cast<int32_t>(rem = remaining_.load(std::memory_order_acquire)) > 0) {
            WaitOnAddress(&remaining_, &rem, sizeof(rem), INFINITE);
        }

        busy_.store(false, std::memory_order_release);
        return true;
    }

private:
    struct WorkerArg {
        ParallelForPool* pool;
        uint32_t         worker_idx;
    };

    inline void drain_work() {
        const int32_t cnt = job_count_;
        const ParallelForInvokeFn fn = job_invoke_;
        void* const ctx = job_payload_;
        if (!fn) return;
        while (true) {
            if (next_idx_.load(std::memory_order_relaxed) >= cnt) break;
            const int32_t idx = next_idx_.fetch_add(1, std::memory_order_relaxed);
            if (idx >= cnt) break;
            fn(ctx, idx);
        }
    }

    static void run_range_seh(int32_t count, ParallelForInvokeFn fn, void* ctx) noexcept {
        if (!fn || count <= 0) return;
        uint32_t fault_code = 0u;
        if (!seh_try_call([&]() {
                for (int32_t i = 0; i < count; ++i) fn(ctx, i);
            }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(fn), "ParallelFor::inline");
        }
    }

    void drain_work_seh() noexcept {
        uint32_t fault_code = 0u;
        if (!seh_try_call([this]() {
                drain_work();
            }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(job_invoke_), "ParallelFor::drain");
        }
    }

    static DWORD WINAPI worker_entry(LPVOID param) {
        install_thread_stack_guarantee(32768u);
        auto* arg = static_cast<WorkerArg*>(param);
        arg->pool->worker_loop(arg->worker_idx);
        return 0;
    }

    void worker_loop(uint32_t worker_idx) {
        const uint32_t my_lane = worker_idx + 1;
        uint32_t seen_gen = 0;

        while (true) {
            uint32_t cur_gen = generation_.load(std::memory_order_acquire);
            for (int spin = 0; cur_gen == seen_gen && spin < 1800; ++spin) {
                _mm_pause();
                cur_gen = generation_.load(std::memory_order_acquire);
            }
            while (cur_gen == seen_gen) {
                WaitOnAddress(&generation_, &seen_gen, sizeof(seen_gen), INFINITE);
                cur_gen = generation_.load(std::memory_order_acquire);
            }
            seen_gen = cur_gen;

            if (stop_.load(std::memory_order_acquire)) break;

            if (my_lane < job_lanes_) {
                g_in_parallel_for = true;
                drain_work_seh();
                g_in_parallel_for = false;
                if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    WakeByAddressSingle(&remaining_);
                }
            }
        }
    }

    std::atomic<bool>      initialized_{false};
    std::atomic<bool>      stop_{false};
    std::atomic<bool>      busy_{false};
    std::atomic<bool>      in_frame_{false};
    alignas(64) std::atomic<uint32_t> generation_{0};
    alignas(64) std::atomic<int32_t>  next_idx_{0};
    alignas(64) std::atomic<uint32_t> remaining_{0};

    int32_t                job_count_   = 0;
    ParallelForInvokeFn    job_invoke_  = nullptr;
    void*                  job_payload_ = nullptr;
    uint32_t               job_lanes_   = 0;

    uint32_t               worker_count_ = 0;
    HANDLE                 threads_[kMaxWorkers]{};
    WorkerArg              args_[kMaxWorkers]{};
};

// Ultra-low-latency hybrid spin/WaitOnAddress multi-core strip pool for PWBlockRender.
// Splits large horizontal render blocks across N worker threads + calling thread.
// Supports both 1:1 (dst_mode <= 1) and zoomed-out NxN box-filter (dst_mode > 1) strips!
// Safe under concurrent CSP callers: uses a try-lock (non-blocking atomic flag) so if
// another thread already owns the pool, the second caller runs inline immediately with
// zero contention or oversubscription!
class TurboWorkerPool {
public:
    static constexpr uint32_t kMaxWorkers = 15; // + calling thread = up to 16 threads

    TurboWorkerPool() = default;
    ~TurboWorkerPool() { shutdown(); }

    void init(uint32_t total_threads) {
        if (initialized_.load(std::memory_order_acquire)) return;
        if (total_threads < 2) return;
        uint32_t want_workers = total_threads - 1;
        if (want_workers > kMaxWorkers) want_workers = kMaxWorkers;

        stop_.store(false, std::memory_order_relaxed);
        generation_.store(0, std::memory_order_relaxed);

        uint32_t created = 0;
        for (uint32_t i = 0; i < want_workers; ++i) {
            args_[created].pool = this;
            args_[created].worker_idx = created;
            HANDLE ht = CreateThread(
                nullptr, 256u * 1024u, &worker_entry, &args_[created],
                STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr
            );
            if (ht) {
                threads_[created] = ht;
                ++created;
            }
        }
        worker_count_ = created;
        initialized_.store(created > 0, std::memory_order_release);
    }

    // Thread-safe lazy initialization (preserves exact Gen-0 sizeof(TurboWorkerPool)!)
    void ensure_init(uint32_t total_threads) noexcept {
        if (initialized_.load(std::memory_order_acquire) || total_threads < 2u) return;
        static SRWLOCK s_lazy_init_lock = SRWLOCK_INIT;
        AcquireSRWLockExclusive(&s_lazy_init_lock);
        if (!initialized_.load(std::memory_order_acquire)) {
            init(total_threads);
        }
        ReleaseSRWLockExclusive(&s_lazy_init_lock);
    }

    void shutdown() {
        if (!initialized_.exchange(false, std::memory_order_seq_cst)) return;
        while (busy_.load(std::memory_order_seq_cst)) {
            Sleep(1);
        }
        stop_.store(true, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
        WakeByAddressAll(&generation_);
        for (uint32_t i = 0; i < worker_count_; ++i) {
            if (threads_[i]) {
                WaitForSingleObject(threads_[i], INFINITE);
                CloseHandle(threads_[i]);
                threads_[i] = nullptr;
            }
        }
        worker_count_ = 0;
    }

    // Dispatches fn over horizontal strips of `br`. Returns true if executed multi-threaded.
    bool dispatch_strips(const PWBlockRender* br, KernelFn fn, int32_t min_pixels) {
        if (!br || !fn) return false;
        if (!initialized_.load(std::memory_order_acquire)) {
            call_kernel_seh(fn, const_cast<PWBlockRender*>(br));
            return false;
        }
        const int32_t step  = (br->dst_mode > 1) ? br->dst_mode : 1;
        const int32_t dst_h = (br->height + step - 1) / step;
        const int64_t pixels = static_cast<int64_t>(br->width) * static_cast<int64_t>(br->height);
        if (pixels < min_pixels || dst_h < 16) {
            call_kernel_seh(fn, const_cast<PWBlockRender*>(br));
            return false;
        }

        // Non-blocking ownership: if another CSP thread is currently using the pool, run inline.
        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
            call_kernel_seh(fn, const_cast<PWBlockRender*>(br));
            return false;
        }
        if (!initialized_.load(std::memory_order_seq_cst) || stop_.load(std::memory_order_acquire) || worker_count_ == 0) {
            busy_.store(false, std::memory_order_release);
            call_kernel_seh(fn, const_cast<PWBlockRender*>(br));
            return false;
        }

        // v3.5.16 CRITICAL DEADLOCK FIX: Always run all `total_lanes` workers so every worker
        // checks in on every generation (zero lagging-worker race / zero remaining_ underflow!).
        const uint32_t total_lanes = worker_count_ + 1;
        if (dst_h < static_cast<int32_t>(total_lanes * 4u) || total_lanes < 2) {
            busy_.store(false, std::memory_order_release);
            call_kernel_seh(fn, const_cast<PWBlockRender*>(br));
            return false;
        }
        const uint32_t active_lanes = total_lanes;

        job_br_     = br;
        job_fn_     = fn;
        job_lanes_  = active_lanes;
        remaining_.store(worker_count_, std::memory_order_relaxed);

        // Wake workers
        generation_.fetch_add(1, std::memory_order_release);
        WakeByAddressAll(&generation_);

        // Calling thread executes strip 0 (SEH protected)!
        run_strip_seh(0, active_lanes, br, fn);

        // Wait for workers (short spin for sub-millisecond tiles, then zero-CPU WaitOnAddress)
        uint32_t rem = remaining_.load(std::memory_order_acquire);
        for (int spin = 0; static_cast<int32_t>(rem) > 0 && spin < 300; ++spin) {
            _mm_pause();
            rem = remaining_.load(std::memory_order_acquire);
        }
        while (static_cast<int32_t>(rem = remaining_.load(std::memory_order_acquire)) > 0) {
            WaitOnAddress(&remaining_, &rem, sizeof(rem), INFINITE);
        }

        busy_.store(false, std::memory_order_release);
        return true;
    }

    uint32_t total_threads() const { return worker_count_ + 1; }

private:
    struct WorkerArg {
        TurboWorkerPool* pool;
        uint32_t         worker_idx;
    };

    static void call_kernel_seh(KernelFn fn, PWBlockRender* br) noexcept {
        if (!fn || !br) return;
        uint32_t fault_code = 0u;
        if (!seh_try_call([fn, br]() { fn(br); }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(fn), "TurboWorkerPool::kernel");
        }
    }

    static void run_strip(uint32_t lane, uint32_t lanes, const PWBlockRender* src_br, KernelFn fn) {
        const int32_t step  = (src_br->dst_mode > 1) ? src_br->dst_mode : 1;
        const int32_t dst_h = (src_br->height + step - 1) / step;
        const int32_t dy0   = static_cast<int32_t>((static_cast<int64_t>(dst_h) * lane) / lanes);
        const int32_t dy1   = static_cast<int32_t>((static_cast<int64_t>(dst_h) * (lane + 1)) / lanes);
        if (dy1 <= dy0) return;

        const int32_t sy0 = dy0 * step;
        int32_t       sy1 = dy1 * step;
        if (sy1 > src_br->height) sy1 = src_br->height;
        if (sy1 <= sy0) return;

        PWBlockRender sub = *src_br;
        sub.height = sy1 - sy0;
        if (sub.src_rgb)   sub.src_rgb   += static_cast<int64_t>(sy0) * sub.src_rgb_stride;
        if (sub.src_alpha) sub.src_alpha += static_cast<int64_t>(sy0) * sub.src_alpha_stride;
        if (sub.mask)      sub.mask      += static_cast<int64_t>(sy0) * sub.mask_stride;
        if (sub.dst_rgb)   sub.dst_rgb   += static_cast<int64_t>(dy0) * sub.dst_rgb_stride;
        if (sub.dst_alpha) sub.dst_alpha += static_cast<int64_t>(dy0) * sub.dst_alpha_stride;
        fn(&sub);
    }

    static void run_strip_seh(uint32_t lane, uint32_t lanes, const PWBlockRender* src_br, KernelFn fn) noexcept {
        if (!src_br || !fn) return;
        uint32_t fault_code = 0u;
        if (!seh_try_call([lane, lanes, src_br, fn]() {
                run_strip(lane, lanes, src_br, fn);
            }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(fn), "TurboWorkerPool::strip");
        }
    }

    static DWORD WINAPI worker_entry(LPVOID param) {
        install_thread_stack_guarantee(32768u);
        auto* arg = static_cast<WorkerArg*>(param);
        arg->pool->worker_loop(arg->worker_idx);
        return 0;
    }

    void worker_loop(uint32_t worker_idx) {
        const uint32_t my_lane = worker_idx + 1;
        uint32_t seen_gen = 0;

        while (true) {
            uint32_t cur_gen = generation_.load(std::memory_order_acquire);
            // Brief spin so back-to-back tiles wake in <1 us, then immediately yield to zero-CPU WaitOnAddress!
            for (int spin = 0; cur_gen == seen_gen && spin < 200; ++spin) {
                _mm_pause();
                cur_gen = generation_.load(std::memory_order_acquire);
            }
            while (cur_gen == seen_gen) {
                WaitOnAddress(&generation_, &seen_gen, sizeof(seen_gen), INFINITE);
                cur_gen = generation_.load(std::memory_order_acquire);
            }
            seen_gen = cur_gen;

            if (stop_.load(std::memory_order_acquire)) break;

            const uint32_t lanes = job_lanes_;
            if (my_lane < lanes) {
                run_strip_seh(my_lane, lanes, job_br_, job_fn_);
                if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    WakeByAddressSingle(&remaining_);
                }
            }
        }
    }

    std::atomic<bool>      initialized_{false};
    std::atomic<bool>      stop_{false};
    std::atomic<bool>      busy_{false};
    std::atomic<bool>      in_frame_{false};
    alignas(64) std::atomic<uint32_t> generation_{0};
    alignas(64) std::atomic<uint32_t> remaining_{0};

    const PWBlockRender*   job_br_    = nullptr;
    KernelFn               job_fn_    = nullptr;
    uint32_t               job_lanes_ = 0;

    uint32_t               worker_count_ = 0;
    HANDLE                 threads_[kMaxWorkers]{};
    WorkerArg              args_[kMaxWorkers]{};
};

// ============================================================================
// v3.7.6: Exact-Count, Burst-Warm FastCanvasPool (Per-Generation, 0 Gen-0 ABI Impact!)
//
// Fixes the #1 measured pan/zoom/playback bottleneck from live 100Hz profiles
// (47.7% of UI blocked samples in ParallelForPool::WaitOnAddress!):
//   1. Physical-core cap (e.g. 7 workers + UI = 8 physical cores on Ryzen 7 7800X3D)
//      eliminates SMT sibling oversubscription & offscreen+0x130 spinlock convoys.
//   2. Per-worker wake_gen + Dekker sleeping flag: dispatches ONLY min(count-1, workers)
//      threads (never wakes idle workers, never waits for idle workers, zero underflow!).
//   3. 1.5ms QPC-bounded burst-warm spin: intra-frame ClearRect -> FillRect -> CopyRect ->
//      CompositeRect -> ViewportResample -> ScreenBlit wake in <0.5us with ZERO kernel
//      syscalls or OS scheduler jitter; drops cleanly to 0.00% CPU WaitOnAddress when idle!
// ============================================================================
class FastCanvasPool {
public:
    static constexpr uint32_t kMaxWorkers = 15; // up to 16 physical cores

    FastCanvasPool() = default;
    ~FastCanvasPool() { shutdown(false); }

    void init(uint32_t requested_total_threads = 0, bool allow_smt = false, uint32_t burst_warm_us = 1200u, bool above_normal_prio = true) noexcept {
        if (initialized_.load(std::memory_order_acquire)) return;
        QueryPerformanceFrequency(&qpc_freq_);
        if (qpc_freq_.QuadPart <= 0) qpc_freq_.QuadPart = 10000000LL;
        // v3.7.48: In-frame adaptive warm spin (1200us strictly while WM_PAINT is active,
        // 120us between frames -> 0.00% CPU WaitOnAddress between frames so DWM/input hooks
        // are never starved, while intra-frame ClearRect->ParallelFor->CopyRect->Blit wakes in <0.5us!).
        warm_ticks_          = (qpc_freq_.QuadPart * 120LL) / 1000000LL;
        burst_warm_ticks_    = (qpc_freq_.QuadPart * static_cast<int64_t>(burst_warm_us)) / 1000000LL;
        stroke_warm_ticks_   = (qpc_freq_.QuadPart * 4500LL) / 1000000LL;
        burst_window_ticks_  = (qpc_freq_.QuadPart * 30000LL) / 1000000LL;

        uint32_t target_total = 2u;
        if (allow_smt) {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            const uint32_t logical = (si.dwNumberOfProcessors >= 2u) ? si.dwNumberOfProcessors : 2u;
            target_total = (logical > 4u) ? (logical - 2u) : logical;
            if (requested_total_threads >= 2u && requested_total_threads < target_total) {
                target_total = requested_total_threads;
            }
        } else {
            const uint32_t phys = detect_physical_core_count();
            // Reserve 1 physical core for OS/DWM/Wintab (matches interactive_cap = phys - 1 in detour_parallel_for:
            // UI + 6 workers = 7 physical cores on 8C X3D for large soft brushes, 0 core starvation!).
            target_total = (phys > 2u) ? (phys - 1u) : phys;
            if (requested_total_threads >= 2u && requested_total_threads < target_total) {
                target_total = requested_total_threads;
            }
        }
        if (target_total < 2u) target_total = 2u;
        uint32_t want = target_total - 1u;
        if (want > kMaxWorkers) want = kMaxWorkers;

        stop_.store(false, std::memory_order_relaxed);
        uint32_t created = 0;
        for (uint32_t i = 0; i < want; ++i) {
            workers_[created].wake_gen.store(0, std::memory_order_relaxed);
            workers_[created].sleeping.store(false, std::memory_order_relaxed);
            args_[created].pool = this;
            args_[created].worker_idx = created;
            // Pure-SIMD SMT resample workers use <32 KB stack (256 KB reservation saves 75% stack VA);
            // general canvas ParallelFor workers keep default 1 MB stack for arbitrary CSP callbacks.
            const SIZE_T stack_sz = allow_smt ? (256u * 1024u) : 0u;
            const DWORD  flags    = allow_smt ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0u;
            HANDLE ht = CreateThread(nullptr, stack_sz, &worker_entry, &args_[created], flags, nullptr);
            if (ht) {
                threads_[created] = ht;
                if (above_normal_prio) {
                    // Match CSP's high-priority render worker level so background AV/indexers/compilers
                    // never preempt a render worker while the UI thread waits in WaitOnAddress!
                    SetThreadPriority(ht, THREAD_PRIORITY_ABOVE_NORMAL);
                }
                ++created;
            }
        }
        worker_count_ = created;
        initialized_.store(created > 0, std::memory_order_release);
    }

    // Thread-safe lazy initialization for infrequently used secondary pools (e.g. CPU ResampleRect)
    void ensure_init(uint32_t requested_total_threads = 0, bool allow_smt = false, uint32_t burst_warm_us = 1200u, bool above_normal_prio = true) noexcept {
        if (initialized_.load(std::memory_order_acquire)) return;
        AcquireSRWLockExclusive(&init_lock_);
        if (!initialized_.load(std::memory_order_acquire)) {
            init(requested_total_threads, allow_smt, burst_warm_us, above_normal_prio);
        }
        ReleaseSRWLockExclusive(&init_lock_);
    }

    void shutdown(bool process_terminating = false) noexcept {
        if (!process_terminating) AcquireSRWLockExclusive(&init_lock_);
        if (!initialized_.exchange(false, std::memory_order_seq_cst)) {
            if (!process_terminating) ReleaseSRWLockExclusive(&init_lock_);
            return;
        }
        if (!process_terminating) {
            while (busy_.load(std::memory_order_seq_cst)) {
                Sleep(1);
            }
        }
        stop_.store(true, std::memory_order_release);
        for (uint32_t i = 0; i < worker_count_; ++i) {
            workers_[i].wake_gen.fetch_add(1, std::memory_order_seq_cst);
            WakeByAddressSingle(&workers_[i].wake_gen);
        }
        for (uint32_t i = 0; i < worker_count_; ++i) {
            if (threads_[i]) {
                if (!process_terminating) {
                    WaitForSingleObject(threads_[i], INFINITE);
                }
                CloseHandle(threads_[i]);
                threads_[i] = nullptr;
            }
        }
        worker_count_ = 0;
        if (!process_terminating) ReleaseSRWLockExclusive(&init_lock_);
    }

    uint32_t worker_count() const noexcept { return worker_count_; }
    uint64_t dispatches()   const noexcept { return stat_dispatches_.load(std::memory_order_relaxed); }
    uint64_t warm_wakes()   const noexcept { return stat_warm_wakes_.load(std::memory_order_relaxed); }
    uint64_t cold_wakes()   const noexcept { return stat_cold_wakes_.load(std::memory_order_relaxed); }
    uint64_t inline_c2()    const noexcept { return stat_inline_c2_.load(std::memory_order_relaxed); }
    bool     is_busy()      const noexcept { return busy_.load(std::memory_order_acquire); }
    const std::atomic<bool>* busy_flag_ptr() const noexcept { return &busy_; }
    int64_t  warm_ticks()   const noexcept { return warm_ticks_; }
    int64_t  qpc_freq()     const noexcept { return qpc_freq_.QuadPart; }
    void     set_in_frame(bool active) noexcept {
        in_frame_.store(active, std::memory_order_release);
        if (!active) active_burst_workers_.store(0u, std::memory_order_relaxed);
    }
    void     set_brush_warm(bool active) noexcept { brush_warm_.store(active, std::memory_order_release); }

    bool dispatch(int32_t count, ParallelForInvokeFn invoke, void* payload, uint32_t max_threads) noexcept {
        if (count <= 0 || !invoke) return false;
        if (count == 1 || max_threads <= 1 || g_in_parallel_for ||
            !initialized_.load(std::memory_order_acquire)) {
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }

        // v3.8.6 FIX: Tiny 2-item brush dabs (15x14..114x114) take <20-60us inline vs 150-250us
        // cold WaitOnAddress wakeup! When worker 0 is sleeping AND recent count==2 items averaged
        // < 130us/item, run inline with 0 kernel wakes. Probe every 32nd call so heavy multi-layer
        // 2-tile dabs (>=130us/item) immediately re-enable MT!
        if (count == 2 && workers_[0].sleeping.load(std::memory_order_relaxed)) {
            const uint32_t ema_us = ema_c2_item_us_.load(std::memory_order_relaxed);
            const uint32_t seq    = c2_probe_seq_.fetch_add(1, std::memory_order_relaxed);
            if (ema_us < 130u && (seq & 31u) != 0u) {
                LARGE_INTEGER t0{}, t1{};
                QueryPerformanceCounter(&t0);
                const bool prev = g_in_parallel_for;
                g_in_parallel_for = true;
                run_range_seh(2, invoke, payload);
                g_in_parallel_for = prev;
                QueryPerformanceCounter(&t1);
                const uint64_t per_item_us = (t1.QuadPart > t0.QuadPart)
                    ? static_cast<uint64_t>(((t1.QuadPart - t0.QuadPart) * 500000LL) / qpc_freq_.QuadPart)
                    : 1ULL;
                const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(per_item_us, 50000ULL));
                ema_c2_item_us_.store((ema_us * 3u + clamped) >> 2, std::memory_order_relaxed);
                stat_inline_c2_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }

        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }
        if (!initialized_.load(std::memory_order_seq_cst) || stop_.load(std::memory_order_acquire) || worker_count_ == 0) {
            busy_.store(false, std::memory_order_release);
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }

        uint32_t active_workers = worker_count_;
        const uint32_t req_workers = static_cast<uint32_t>(count - 1);
        const uint32_t max_workers = max_threads - 1u;
        if (req_workers < active_workers) active_workers = req_workers;
        if (max_workers < active_workers) active_workers = max_workers;
        if (active_workers == 0) {
            busy_.store(false, std::memory_order_release);
            const bool prev = g_in_parallel_for;
            g_in_parallel_for = true;
            run_range_seh(count, invoke, payload);
            g_in_parallel_for = prev;
            return false;
        }

        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        const int64_t prev_qpc = last_dispatch_qpc_.exchange(now_qpc.QuadPart, std::memory_order_relaxed);
        const bool in_burst = (prev_qpc > 0 && (now_qpc.QuadPart - prev_qpc) <= burst_window_ticks_);
        active_burst_workers_.store(
            in_burst ? std::min<uint32_t>(active_workers, 6u) : 0u,
            std::memory_order_relaxed
        );

        job_count_   = count;
        job_invoke_  = invoke;
        job_payload_ = payload;
        next_idx_.store(0, std::memory_order_relaxed);
        remaining_.store(active_workers, std::memory_order_release);

        uint64_t local_warm = 0;
        uint64_t local_cold = 0;
        for (uint32_t i = 0; i < active_workers; ++i) {
            workers_[i].wake_gen.fetch_add(1, std::memory_order_seq_cst);
            if (workers_[i].sleeping.load(std::memory_order_seq_cst)) {
                WakeByAddressSingle(&workers_[i].wake_gen);
                ++local_cold;
            } else {
                ++local_warm;
            }
        }
        stat_dispatches_.fetch_add(1, std::memory_order_relaxed);
        if (local_warm) stat_warm_wakes_.fetch_add(local_warm, std::memory_order_relaxed);
        if (local_cold) stat_cold_wakes_.fetch_add(local_cold, std::memory_order_relaxed);

        const bool prev = g_in_parallel_for;
        g_in_parallel_for = true;
        if (count == 2) {
            LARGE_INTEGER c2_t0{}, c2_t1{};
            QueryPerformanceCounter(&c2_t0);
            const int32_t done_here = drain_work_counted_seh();
            QueryPerformanceCounter(&c2_t1);
            if (done_here > 0) {
                const uint64_t elapsed_us = (c2_t1.QuadPart > c2_t0.QuadPart)
                    ? static_cast<uint64_t>(((c2_t1.QuadPart - c2_t0.QuadPart) * 1000000LL) / qpc_freq_.QuadPart)
                    : 1ULL;
                const uint32_t per_item = static_cast<uint32_t>(std::min<uint64_t>(elapsed_us / static_cast<uint64_t>(done_here), 50000ULL));
                const uint32_t old_ema  = ema_c2_item_us_.load(std::memory_order_relaxed);
                ema_c2_item_us_.store((old_ema * 3u + per_item) >> 2, std::memory_order_relaxed);
            }
        } else {
            drain_work_seh();
        }
        g_in_parallel_for = prev;

        uint32_t rem = remaining_.load(std::memory_order_acquire);
        for (int spin = 0; static_cast<int32_t>(rem) > 0 && spin < 3500; ++spin) {
            _mm_pause();
            rem = remaining_.load(std::memory_order_acquire);
        }
        while (static_cast<int32_t>(rem = remaining_.load(std::memory_order_acquire)) > 0) {
            WaitOnAddress(&remaining_, &rem, sizeof(rem), INFINITE);
        }

        busy_.store(false, std::memory_order_release);
        return true;
    }

    // Dedicated leaf-compute dispatch (Engine 81b ResampleRect):
    // Safe to call from inside an outer g_fast_canvas_pool ParallelFor worker because this pool
    // is a separate leaf-only worker set whose tasks perform pure pixel math with zero CSP calls
    // or locks (zero deadlock risk!). Keeps all active_workers warm during back-to-back bursts.
    bool dispatch_leaf(int32_t count, ParallelForInvokeFn invoke, void* payload, uint32_t max_threads) noexcept {
        if (count <= 0 || !invoke) return false;
        if (count == 1 || max_threads <= 1 ||
            !initialized_.load(std::memory_order_acquire)) {
            run_range_seh(count, invoke, payload);
            return false;
        }

        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
            run_range_seh(count, invoke, payload);
            return false;
        }
        if (!initialized_.load(std::memory_order_seq_cst) || stop_.load(std::memory_order_acquire) || worker_count_ == 0) {
            busy_.store(false, std::memory_order_release);
            run_range_seh(count, invoke, payload);
            return false;
        }

        uint32_t active_workers = worker_count_;
        const uint32_t req_workers = static_cast<uint32_t>(count - 1);
        const uint32_t max_workers = max_threads - 1u;
        if (req_workers < active_workers) active_workers = req_workers;
        if (max_workers < active_workers) active_workers = max_workers;
        if (active_workers == 0) {
            busy_.store(false, std::memory_order_release);
            run_range_seh(count, invoke, payload);
            return false;
        }

        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        const int64_t prev_qpc = last_dispatch_qpc_.exchange(now_qpc.QuadPart, std::memory_order_relaxed);
        const bool in_burst = (prev_qpc > 0 && (now_qpc.QuadPart - prev_qpc) <= burst_window_ticks_);
        if (in_frame_.load(std::memory_order_relaxed)) {
            const uint32_t prev_bw = active_burst_workers_.load(std::memory_order_relaxed);
            if (active_workers > prev_bw) {
                active_burst_workers_.store(active_workers, std::memory_order_relaxed);
            }
        } else {
            active_burst_workers_.store(in_burst ? active_workers : 0u, std::memory_order_relaxed);
        }

        job_count_   = count;
        job_invoke_  = invoke;
        job_payload_ = payload;
        next_idx_.store(0, std::memory_order_relaxed);
        remaining_.store(active_workers, std::memory_order_release);

        uint64_t local_warm = 0;
        uint64_t local_cold = 0;
        for (uint32_t i = 0; i < active_workers; ++i) {
            workers_[i].wake_gen.fetch_add(1, std::memory_order_seq_cst);
            if (workers_[i].sleeping.load(std::memory_order_seq_cst)) {
                WakeByAddressSingle(&workers_[i].wake_gen);
                ++local_cold;
            } else {
                ++local_warm;
            }
        }
        stat_dispatches_.fetch_add(1, std::memory_order_relaxed);
        if (local_warm) stat_warm_wakes_.fetch_add(local_warm, std::memory_order_relaxed);
        if (local_cold) stat_cold_wakes_.fetch_add(local_cold, std::memory_order_relaxed);

        drain_work_seh();

        uint32_t rem = remaining_.load(std::memory_order_acquire);
        for (int spin = 0; static_cast<int32_t>(rem) > 0 && spin < 20000; ++spin) {
            _mm_pause();
            rem = remaining_.load(std::memory_order_acquire);
        }
        while (static_cast<int32_t>(rem = remaining_.load(std::memory_order_acquire)) > 0) {
            WaitOnAddress(&remaining_, &rem, sizeof(rem), INFINITE);
        }

        busy_.store(false, std::memory_order_release);
        return true;
    }

private:
    struct alignas(64) WorkerSlot {
        std::atomic<uint32_t> wake_gen{0};
        std::atomic<bool>     sleeping{false};
    };
    struct WorkerArg {
        FastCanvasPool* pool;
        uint32_t        worker_idx;
    };

    inline int32_t drain_work_counted() {
        const int32_t cnt = job_count_;
        const ParallelForInvokeFn fn = job_invoke_;
        void* const ctx = job_payload_;
        if (!fn) return 0;
        int32_t done = 0;
        while (true) {
            if (next_idx_.load(std::memory_order_relaxed) >= cnt) break;
            const int32_t idx = next_idx_.fetch_add(1, std::memory_order_relaxed);
            if (idx >= cnt) break;
            fn(ctx, idx);
            ++done;
        }
        return done;
    }

    static void run_range_seh(int32_t count, ParallelForInvokeFn fn, void* ctx) noexcept {
        if (!fn || count <= 0) return;
        uint32_t fault_code = 0u;
        if (!seh_try_call([&]() {
                for (int32_t i = 0; i < count; ++i) fn(ctx, i);
            }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(fn), "FastCanvasPool::inline");
        }
    }

    int32_t drain_work_counted_seh() noexcept {
        int32_t done = 0;
        uint32_t fault_code = 0u;
        if (!seh_try_call([this, &done]() {
                done = drain_work_counted();
            }, &fault_code)) {
            CrashShieldRegistry::get().record_fault(
                ShieldEngine::WorkerPool, fault_code, reinterpret_cast<uintptr_t>(job_invoke_), "FastCanvasPool::drain");
        }
        return done;
    }

    void drain_work_seh() noexcept {
        (void)drain_work_counted_seh();
    }

    static DWORD WINAPI worker_entry(LPVOID param) {
        install_thread_stack_guarantee(32768u);
        auto* arg = static_cast<WorkerArg*>(param);
        arg->pool->worker_loop(arg->worker_idx);
        return 0;
    }

    void worker_loop(uint32_t worker_idx) noexcept {
        WorkerSlot& w = workers_[worker_idx];
        uint32_t seen_gen = 0;
        bool had_job = false;

        while (true) {
            uint32_t cur_gen = w.wake_gen.load(std::memory_order_acquire);
            if (cur_gen == seen_gen && had_job && warm_ticks_ > 0) {
                const uint32_t burst_w  = active_burst_workers_.load(std::memory_order_relaxed);
                const bool     in_frm   = in_frame_.load(std::memory_order_acquire);
                const bool     stroke_w = brush_warm_.load(std::memory_order_acquire);
                const int64_t  eff_warm =
                    (in_frm && worker_idx < burst_w) ? burst_warm_ticks_ :
                    (stroke_w && worker_idx < 2u && burst_w >= 1u) ? stroke_warm_ticks_ :
                    warm_ticks_;
                LARGE_INTEGER t0{}, t1{};
                QueryPerformanceCounter(&t0);
                while (cur_gen == seen_gen) {
                    for (int k = 0; k < 256 && cur_gen == seen_gen; ++k) {
                        _mm_pause();
                        cur_gen = w.wake_gen.load(std::memory_order_acquire);
                    }
                    if (cur_gen != seen_gen) break;
                    QueryPerformanceCounter(&t1);
                    const int64_t elapsed = t1.QuadPart - t0.QuadPart;
                    if (elapsed >= eff_warm) break;
                    const bool still_frm = in_frame_.load(std::memory_order_relaxed);
                    const bool still_stk = (worker_idx < 2u && brush_warm_.load(std::memory_order_relaxed));
                    if (in_frm && !still_frm && !still_stk && elapsed >= warm_ticks_) break;
                    if (stroke_w && !still_stk && !still_frm && elapsed >= warm_ticks_) break;
                }
            }
            while (cur_gen == seen_gen) {
                w.sleeping.store(true, std::memory_order_seq_cst);
                cur_gen = w.wake_gen.load(std::memory_order_seq_cst);
                if (cur_gen == seen_gen) {
                    WaitOnAddress(&w.wake_gen, &seen_gen, sizeof(seen_gen), INFINITE);
                    cur_gen = w.wake_gen.load(std::memory_order_acquire);
                }
                w.sleeping.store(false, std::memory_order_relaxed);
            }
            seen_gen = cur_gen;

            if (stop_.load(std::memory_order_acquire)) break;

            had_job = true;
            g_in_parallel_for = true;
            drain_work_seh();
            g_in_parallel_for = false;
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                WakeByAddressSingle(&remaining_);
            }
        }
    }

    std::atomic<bool>      initialized_{false};
    SRWLOCK                init_lock_ = SRWLOCK_INIT;
    std::atomic<bool>      stop_{false};
    std::atomic<bool>      busy_{false};
    std::atomic<bool>      in_frame_{false};
    std::atomic<bool>      brush_warm_{false};
    LARGE_INTEGER          qpc_freq_{};
    int64_t                warm_ticks_         = 0;
    int64_t                burst_warm_ticks_   = 0;
    int64_t                stroke_warm_ticks_  = 0;
    int64_t                burst_window_ticks_ = 0;
    std::atomic<int64_t>   last_dispatch_qpc_{0};
    std::atomic<uint32_t>  active_burst_workers_{0};
    std::atomic<uint32_t>  ema_c2_item_us_{200u};
    std::atomic<uint32_t>  c2_probe_seq_{0u};

    alignas(64) std::atomic<int32_t>  next_idx_{0};
    alignas(64) std::atomic<uint32_t> remaining_{0};

    int32_t                job_count_   = 0;
    ParallelForInvokeFn    job_invoke_  = nullptr;
    void*                  job_payload_ = nullptr;

    uint32_t               worker_count_ = 0;
    WorkerSlot             workers_[kMaxWorkers]{};
    HANDLE                 threads_[kMaxWorkers]{};
    WorkerArg              args_[kMaxWorkers]{};

    std::atomic<uint64_t>  stat_dispatches_{0};
    std::atomic<uint64_t>  stat_warm_wakes_{0};
    std::atomic<uint64_t>  stat_cold_wakes_{0};
    std::atomic<uint64_t>  stat_inline_c2_{0};
};

} // namespace csp_turbo
