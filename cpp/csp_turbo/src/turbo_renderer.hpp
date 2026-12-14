#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <mutex>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// CSP-Turbo v3.0 — Custom Hyper-Efficient Renderer Core Engines
//
//   Engine 24: Adaptive TTAS _mm_pause() SpinLock (replaces 0x1420F92E0)
//              Eliminates 12.3% boost::thread::yield() -> SleepEx(0) stalls &
//              multi-millisecond animation FPS jitter across all 31 lock sites!
//
//   Engine 27: Lock-Striped Virtual Memory Tile Slab Pool (replaces 0x1420FD360
//              & 0x1420FD380). Eliminates ~12% VirtualAlloc/VirtualFree cross-core
//              TLB shootdown IPIs and 64 hard page faults per 256KB tile!
//
//   Engine 26: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler
//              (replaces 0x14343AD50, ~15.5% of animation playback!).
//              Eliminates per-4px calls to 0x1434255D0 and scalar tile checks;
//              uses 1:1 memcpy for unscaled runs and AVX2 _mm256_i32gather_epi32
//              for arbitrary zoom/rotation runs. 100% bit-exact with stock!
// ============================================================================

// ----------------------------------------------------------------------------
// Fast AVX2 zero-fill for warm RAM tile buffers (50x faster than VirtualAlloc
// hard page faults + kernel zeroing).
// v3.5.11 Fix: Keep 64KB..4MB tile slabs L2/L3-cached (_mm256_storeu_si256)!
// Live profiling proved vmovntdq + sfence on 320KB..1MB slabs that are read &
// written microseconds later caused 31.3% total scrubbing/playback stall via
// write-combining DRAM flushes + immediate L3 misses! Use NT only >= 4 MB.
// ----------------------------------------------------------------------------
// v3.7.33: L3-aware NT-store threshold (floor 4 MB, up to L3/4 -> 24 MB on 96 MB X3D!)
// Keeps 4-16 MB temp canvas/folder offscreens L3-hot instead of DRAM-evicted right before paint!
inline size_t zero_memory_nt_threshold_bytes() noexcept {
    static std::atomic<size_t> s_thresh{0};
    size_t v = s_thresh.load(std::memory_order_acquire);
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
                if (info->Relationship == RelationCache && info->Cache.Level == 3 && info->Cache.CacheSize > max_l3) {
                    max_l3 = static_cast<size_t>(info->Cache.CacheSize);
                }
                off += info->Size;
            }
        }
    }
    const size_t q_l3 = max_l3 / 4u;
    v = (q_l3 > 4194304u) ? q_l3 : 4194304u;
    s_thresh.store(v, std::memory_order_release);
    return v;
}

inline void zero_memory_avx2(void* ptr, size_t bytes) noexcept {
    auto* p = reinterpret_cast<uint8_t*>(ptr);
    const __m256i z = _mm256_setzero_si256();
    size_t i = 0;
    if (bytes >= zero_memory_nt_threshold_bytes()) {
        const uintptr_t mis = reinterpret_cast<uintptr_t>(p) & 31u;
        if (mis != 0) {
            const size_t head = 32u - mis;
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), z);
            i = head;
        }
        for (; i + 128 <= bytes; i += 128) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(p + i),      z);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(p + i + 32), z);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(p + i + 64), z);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(p + i + 96), z);
        }
        for (; i + 32 <= bytes; i += 32) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(p + i), z);
        }
        _mm_sfence();
    } else {
        for (; i + 128 <= bytes; i += 128) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i),      z);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i + 32), z);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i + 64), z);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i + 96), z);
        }
        for (; i + 32 <= bytes; i += 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), z);
        }
    }
    if (i < bytes) {
        std::memset(p + i, 0, bytes - i);
    }
}

// ============================================================================
// ENGINE 24: Adaptive TTAS SpinLock (replaces 0x1420F92E0)
//
// Exact CSP struct layout verified at 0x1420F92E0..0x1420F935D:
//   struct ScopedYieldLock {
//       int32_t* mutex;   // +0x00 (0 = unlocked, 1 = locked; CAS @ 0x1420FCD60)
//       int32_t  locked;  // +0x08 (0 or 1)
//       int32_t  flag_c;  // +0x0C (always initialized to 1)
//   };
// Stock bug: on the VERY FIRST missed CAS, immediately calls boost::thread::yield()
// -> SleepEx(0) -> NtDelayExecution kernel syscall!
// Fix: TTAS (read-only relaxed load + _mm_pause() up to pause_spins) before
// SwitchToThread() and Sleep(0). Zero bus-locking CAS traffic while contended!
// ============================================================================
struct ScopedYieldLock {
    int32_t* mutex;
    int32_t  locked;
    int32_t  flag_c;
};

static_assert(sizeof(ScopedYieldLock) == 16, "ScopedYieldLock must be 16 bytes");

inline std::atomic<uint64_t>& e24_slow_waits_50ms() noexcept {
    static std::atomic<uint64_t> s_cnt{0ULL};
    return s_cnt;
}

inline std::atomic<uint64_t>& e24_max_wait_us() noexcept {
    static std::atomic<uint64_t> s_max{0ULL};
    return s_max;
}

inline uint64_t e24_qpc_now() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

inline uint64_t e24_qpc_to_us(uint64_t dt_ticks) noexcept {
    static const uint64_t s_freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    return (dt_ticks * 1000000ULL) / s_freq;
}

inline void e24_note_slow_wait(uint64_t wait_us) noexcept {
    if (wait_us < 50000ULL) return;
    e24_slow_waits_50ms().fetch_add(1ULL, std::memory_order_relaxed);
    uint64_t prev = e24_max_wait_us().load(std::memory_order_relaxed);
    while (wait_us > prev &&
           !e24_max_wait_us().compare_exchange_weak(prev, wait_us, std::memory_order_relaxed)) {
    }
}

inline ScopedYieldLock* ttas_spinlock_acquire(
    ScopedYieldLock* self,
    int32_t*         mutex,
    int32_t          try_only,
    uint32_t         pause_spins,
    TurboStats*      stats,
    bool             track
) noexcept {
    self->mutex  = mutex;
    self->locked = 0;
    self->flag_c = 1;

    auto* atom = reinterpret_cast<std::atomic<int32_t>*>(mutex);

    if (try_only != 0) {
        int32_t expected = 0;
        const bool ok = atom->compare_exchange_strong(
            expected, 1, std::memory_order_acquire, std::memory_order_relaxed
        );
        self->locked = ok ? 1 : 0;
        return self;
    }

    // Uncontended fast path (single CAS)
    int32_t expected = 0;
    if (atom->compare_exchange_strong(
            expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        self->locked = 1;
        return self;
    }

    // Contended path (v3.7.46): ~13us TTAS _mm_pause() -> paced SwitchToThread()/Sleep(0) -> Sleep(1)
    // Live zoom profiling proved 256 pauses (~3us) fell into Sleep(1) (1.5ms kernel stall!) during
    // normal 15-30us TileSlabBlock::LockSlot zeroing, stalling ParallelFor for 21.5% of zoom WM_PAINT!
    const uint32_t eff_spins = (pause_spins > 1024u) ? 1024u : (pause_spins < 512u ? 512u : pause_spins);
    uint32_t spins  = 0;
    uint32_t backoff = 1;
    uint32_t yields = 0;
    bool yielded = false;
    uint64_t yield_q0 = 0ULL;
    for (;;) {
        // Spin reading without invalidating the owner's cache line
        while (atom->load(std::memory_order_relaxed) != 0) {
            if (spins < eff_spins) {
                const uint32_t rem = eff_spins - spins;
                const uint32_t n   = (backoff < rem) ? backoff : rem;
                for (uint32_t i = 0; i < n; ++i) _mm_pause();
                spins += n;
                if (backoff < 64u) backoff <<= 1;
            } else {
                if (!yielded) {
                    yielded = true;
                    yield_q0 = e24_qpc_now();
                }
                for (uint32_t p = 0; p < 32u; ++p) _mm_pause();
                if (atom->load(std::memory_order_relaxed) == 0) break;
                if (yields < 128u) {
                    SwitchToThread();
                    ++yields;
                } else if (yields < 512u) {
                    if ((yields & 7u) == 0u) SwitchToThread();
                    else                     Sleep(0);
                    ++yields;
                } else {
                    Sleep(1);
                }
            }
        }
        expected = 0;
        if (atom->compare_exchange_weak(
                expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            break;
        }
        _mm_pause();
    }

    if (yielded && yield_q0 != 0ULL) {
        const uint64_t q1 = e24_qpc_now();
        if (q1 > yield_q0) {
            e24_note_slow_wait(e24_qpc_to_us(q1 - yield_q0));
        }
    }

    if (track && stats) {
        if (yielded) {
            stats->spinlock_yield_fallbacks.fetch_add(1, std::memory_order_relaxed);
        } else {
            // v3.5.8: TLS-batch contended fast-spin stats (eliminates 99.6% of 4.9M+ cross-core lock xadds!)
            thread_local uint32_t tl_fast_spins = 0;
            if ((++tl_fast_spins & 255u) == 0u) {
                stats->spinlock_fast_spins.fetch_add(256u, std::memory_order_relaxed);
            }
        }
    }
    self->locked = 1;
    return self;
}

// Exact match to CSP 5.2.1.0 SpinLock::LockRetryN (0x218FE00):
//   Sets self->mutex = mutex, self->locked = 0, self->flag_c = max_retries.
//   CRITICAL (v3.7.46 + v1.0.4 fix): Stock 0x14218FE00 calls boost::thread::yield() (Sleep(0))
//   and NEVER Sleep(1) or SwitchToThread(). CSP's global LRU tile swap evictor (0x1434EC810) holds
//   the global swap-pool mutex [rbp+0x48] and calls LockRetryN(tile_mutex, 1, 4000) across tiles
//   that may already be locked by the calling thread itself or another worker waiting on [rbp+0x48].
//   Calling SwitchToThread() ~310 times per 4000-retry run yields the UI core to Lowest/Idle
//   background threads under contention (~30ms x 310 ~= 9s/tile). Use pure Sleep(0) (which only
//   yields to equal-or-higher priority threads) PLUS a ~3ms wall-time cap so a busy/self-held
//   tile always exits cleanly with locked=0 inside CSP's bounded-failure contract.
inline ScopedYieldLock* ttas_spinlock_acquire_retry(
    ScopedYieldLock* self,
    int32_t*         mutex,
    int32_t          /*unused_r8*/,
    int32_t          max_retries,
    uint32_t         pause_spins,
    TurboStats*      stats,
    bool             track
) noexcept {
    self->mutex  = mutex;
    self->locked = 0;
    self->flag_c = max_retries;

    if (max_retries <= 0) {
        return self;
    }

    auto* atom = reinterpret_cast<std::atomic<int32_t>*>(mutex);

    // Uncontended fast path (single CAS)
    int32_t expected = 0;
    if (atom->compare_exchange_strong(
            expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        self->locked = 1;
        return self;
    }

    static constexpr uint64_t kMaxRetryWallUs = 3000ULL; // ~3ms cap matching stock bounded retry
    const uint32_t fast_spins = (pause_spins >= 16u) ? 16u : (pause_spins > 0u ? pause_spins : 8u);
    bool yielded = false;
    uint64_t yield_q0 = 0ULL;
    for (int32_t attempt = 1; attempt < max_retries; ++attempt) {
        if (attempt < 16) {
            uint32_t spins = 0;
            uint32_t backoff = 1;
            while (atom->load(std::memory_order_relaxed) != 0 && spins < fast_spins) {
                const uint32_t rem = fast_spins - spins;
                const uint32_t n   = (backoff < rem) ? backoff : rem;
                for (uint32_t i = 0; i < n; ++i) _mm_pause();
                spins += n;
                if (backoff < 8u) backoff <<= 1;
            }
        }
        if (atom->load(std::memory_order_relaxed) != 0) {
            if (!yielded) {
                yielded = true;
                yield_q0 = e24_qpc_now();
            }
            // Pure Sleep(0): matches stock 0x14218FE00 and never yields the UI core to Idle/Lowest threads.
            Sleep(0);
            if (attempt >= 64 && (attempt & 63) == 0 && yield_q0 != 0ULL) {
                const uint64_t q1 = e24_qpc_now();
                if (q1 > yield_q0 && e24_qpc_to_us(q1 - yield_q0) >= kMaxRetryWallUs) {
                    break;
                }
            }
            if (atom->load(std::memory_order_relaxed) != 0) {
                continue;
            }
        }
        expected = 0;
        if (atom->compare_exchange_strong(
                expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            self->locked = 1;
            if (yielded && yield_q0 != 0ULL) {
                const uint64_t q1 = e24_qpc_now();
                if (q1 > yield_q0) {
                    e24_note_slow_wait(e24_qpc_to_us(q1 - yield_q0));
                }
            }
            if (track && stats) {
                if (yielded) {
                    stats->spinlock_yield_fallbacks.fetch_add(1, std::memory_order_relaxed);
                } else {
                    thread_local uint32_t tl_retry_spins = 0;
                    if ((++tl_retry_spins & 255u) == 0u) {
                        stats->spinlock_fast_spins.fetch_add(256u, std::memory_order_relaxed);
                    }
                }
            }
            return self;
        }
    }

    if (yielded && yield_q0 != 0ULL) {
        const uint64_t q1 = e24_qpc_now();
        if (q1 > yield_q0) {
            e24_note_slow_wait(e24_qpc_to_us(q1 - yield_q0));
        }
    }
    if (track && stats && yielded) {
        stats->spinlock_yield_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    self->locked = 0;
    return self;
}

// ============================================================================
// ENGINE 27: Lock-Striped Virtual Memory Tile Slab Pool
//            (replaces 0x1420FD360 VirtualAlloc & 0x1420FD380 VirtualFree)
//
// - Verified 100% paired across CLIPStudioPaint.exe:
//     0x1420FD360 callers: 0x1420E2DD0, 0x1420E2F90
//     0x1420FD380 callers: 0x1420E2760, 0x1420E3120
// - Pools page-aligned buffers from 4 KB up to 1 MB (including 64KB Alpha tiles,
//   256KB RGB tiles, 320KB combined tiles, and scratch arrays).
// - Every recycled allocation is AVX2 zero-filled to preserve VirtualAlloc's
//   zero-initialized page contract 100%.
// - 64-shard pointer->size registry guarantees pointers allocated before DLL
//   load or while disabled always pass safely to ::VirtualFree!
// ============================================================================
// Engine 27v3 (v3.7.51): Thread-local opt-out for VirtualTileSlabPool::alloc zeroing strictly
// inside verified full-overwrite/unused callers (TileCursor::LockCurrentTile @ 0x1434AE200).
inline std::atomic<uint64_t> g_diag_e27v3_zero_skips{0};
inline std::atomic<uint64_t> g_diag_e27v3_saved_bytes{0};
inline thread_local bool     tl_skip_virt_alloc_zero = false;

struct ScopedSkipVirtAllocZero {
    bool prev;
    explicit ScopedSkipVirtAllocZero(bool enable = true) noexcept : prev(tl_skip_virt_alloc_zero) {
        if (enable) tl_skip_virt_alloc_zero = true;
    }
    ~ScopedSkipVirtAllocZero() noexcept {
        tl_skip_virt_alloc_zero = prev;
    }
};

class VirtualTileSlabPool {
public:
    static constexpr size_t kMinPoolBytes      = 4096u;
    static constexpr size_t kMaxPoolBytes      = 1024u * 1024u;        // 1 MB (per-page buckets)
    static constexpr size_t kMaxLargePoolBytes = 64u * 1024u * 1024u;  // 64 MB (large 4K/8K offscreen scratch buffers!)
    static constexpr size_t kNumShards         = 64u;
    // Buckets by 4KB page count: 1..256 pages (4KB..1MB)
    static constexpr size_t kMaxPages          = kMaxPoolBytes / 4096u;

    void set_budget_mb(uint32_t mb) noexcept {
        if (mb < 32)   mb = 32;
        if (mb > 2048) mb = 2048;
        budget_bytes_.store(static_cast<size_t>(mb) * 1024ULL * 1024ULL, std::memory_order_relaxed);
    }

    size_t cached_bytes() const noexcept {
        return cached_bytes_.load(std::memory_order_relaxed);
    }

    void* alloc(int32_t size, bool pool_active, TurboStats* stats, bool track) noexcept {
        if (size <= 0) {
            return ::VirtualAlloc(
                nullptr, static_cast<SIZE_T>(static_cast<int64_t>(size)),
                MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE
            );
        }

        const size_t req = static_cast<size_t>(size);
        const size_t rounded = (req + 4095u) & ~size_t(4095u);

        if (!pool_active || rounded < kMinPoolBytes || rounded > kMaxLargePoolBytes) {
            return ::VirtualAlloc(
                nullptr, req, MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE
            );
        }

        void* ptr = nullptr;
        const bool is_large = (rounded > kMaxPoolBytes);
        if (!is_large) {
            const size_t bidx = (rounded >> 12) - 1; // 0..255
            Bucket& b = buckets_[bidx];
            std::lock_guard<std::mutex> lk(b.mtx);
            if (!b.free_ptrs.empty()) {
                ptr = b.free_ptrs.back();
                b.free_ptrs.pop_back();
            }
        } else {
            // Engine 27b: Recycle 1MB..32MB temporary folder/viewport offscreens (eliminates 56 samples of ZwAllocateVirtualMemory!)
            std::lock_guard<std::mutex> lk(large_mtx_);
            for (size_t i = large_free_.size(); i-- > 0;) {
                if (large_free_[i].second == rounded) {
                    ptr = large_free_[i].first;
                    large_free_[i] = large_free_.back();
                    large_free_.pop_back();
                    break;
                }
            }
        }

        if (ptr) {
            const size_t rem_bytes = cached_bytes_.fetch_sub(rounded, std::memory_order_relaxed) - rounded;
            if (!tl_skip_virt_alloc_zero) {
                zero_memory_avx2(ptr, rounded);
            } else {
                g_diag_e27v3_zero_skips.fetch_add(1, std::memory_order_relaxed);
                g_diag_e27v3_saved_bytes.fetch_add(rounded, std::memory_order_relaxed);
            }
            mark_in_use_ptr(ptr, rounded);
            if (track && stats) {
                thread_local uint32_t tl_hits = 0;
                if (is_large) stats->slab_large_hits.fetch_add(1, std::memory_order_relaxed);
                if (stats->slab_pool_hits.load(std::memory_order_relaxed) == 0u) {
                    stats->slab_pool_hits.fetch_add(1u, std::memory_order_relaxed);
                    stats->slab_pool_bytes.store(rem_bytes, std::memory_order_relaxed);
                } else if ((++tl_hits & 63u) == 0u) {
                    stats->slab_pool_hits.fetch_add(64u, std::memory_order_relaxed);
                    stats->slab_pool_bytes.store(rem_bytes, std::memory_order_relaxed);
                }
            }
            return ptr;
        }

        // Pool miss: allocate via VirtualAlloc and register for future recycling
        ptr = ::VirtualAlloc(
            nullptr, rounded, MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE
        );
        if (ptr) {
            register_ptr(ptr, rounded);
            if (track && stats) {
                stats->slab_pool_misses.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return ptr;
    }

    BOOL free(void* ptr, bool pool_active, TurboStats* stats, bool track) noexcept {
        if (!ptr) {
            return ::VirtualFree(ptr, 0, MEM_RELEASE);
        }

        const size_t cur = cached_bytes_.load(std::memory_order_relaxed);
        const size_t cap = budget_bytes_.load(std::memory_order_relaxed);

        // Gen-0 ABI-safe persistent node optimization (v3.7.2):
        // Keep recycled pointers persistently in reg_ (marking bit 63 = pooled) so 1.7M+ hot
        // tile cycles perform ZERO std::unordered_map node malloc/free allocations!
        size_t rounded = 0;
        bool should_recycle = false;
        bool already_pooled = false;
        if (!try_mark_pooled_or_erase(ptr, pool_active, cur, cap, rounded, should_recycle, already_pooled)) {
            // If already pooled, NEVER VirtualFree a live pooled slab!
            if (already_pooled) return TRUE;
            // Pointer was allocated before DLL load, >64MB, or while pool disabled
            return ::VirtualFree(ptr, 0, MEM_RELEASE);
        }

        if (should_recycle) {
            if (rounded <= kMaxPoolBytes) {
                const size_t bidx = (rounded >> 12) - 1;
                {
                    Bucket& b = buckets_[bidx];
                    std::lock_guard<std::mutex> lk(b.mtx);
                    b.free_ptrs.push_back(ptr);
                }
                const size_t now = cached_bytes_.fetch_add(rounded, std::memory_order_relaxed) + rounded;
                if (track && stats) {
                    thread_local uint32_t tl_rec = 0;
                    if (stats->slab_pool_recycled.load(std::memory_order_relaxed) == 0u) {
                        stats->slab_pool_recycled.fetch_add(1u, std::memory_order_relaxed);
                        stats->slab_pool_bytes.store(now, std::memory_order_relaxed);
                    } else if ((++tl_rec & 63u) == 0u) {
                        stats->slab_pool_recycled.fetch_add(64u, std::memory_order_relaxed);
                        stats->slab_pool_bytes.store(now, std::memory_order_relaxed);
                    }
                }
                return TRUE;
            } else {
                void*  evict_ptr = nullptr;
                size_t evict_sz  = 0;
                {
                    std::lock_guard<std::mutex> lk(large_mtx_);
                    if (large_free_.size() >= 192u) {
                        evict_ptr = large_free_.front().first;
                        evict_sz  = large_free_.front().second;
                        large_free_.erase(large_free_.begin());
                    }
                    large_free_.emplace_back(ptr, rounded);
                }
                if (evict_ptr) {
                    erase_ptr_final(evict_ptr);
                    ::VirtualFree(evict_ptr, 0, MEM_RELEASE);
                    cached_bytes_.fetch_sub(evict_sz, std::memory_order_relaxed);
                }
                const size_t now = cached_bytes_.fetch_add(rounded, std::memory_order_relaxed) + rounded;
                if (track && stats) {
                    stats->slab_pool_recycled.fetch_add(1, std::memory_order_relaxed);
                    stats->slab_pool_bytes.store(now, std::memory_order_relaxed);
                }
                return TRUE;
            }
        }

        return ::VirtualFree(ptr, 0, MEM_RELEASE);
    }

    void drain() noexcept {
        for (size_t i = 0; i < kMaxPages; ++i) {
            std::vector<void*> to_free;
            {
                Bucket& b = buckets_[i];
                std::lock_guard<std::mutex> lk(b.mtx);
                to_free.swap(b.free_ptrs);
            }
            const size_t sz = (i + 1) * 4096u;
            for (void* p : to_free) {
                erase_ptr_final(p);
                ::VirtualFree(p, 0, MEM_RELEASE);
            }
            if (!to_free.empty()) {
                cached_bytes_.fetch_sub(to_free.size() * sz, std::memory_order_relaxed);
            }
        }
        std::vector<std::pair<void*, size_t>> large_free;
        {
            std::lock_guard<std::mutex> lk(large_mtx_);
            large_free.swap(large_free_);
        }
        size_t freed_large = 0;
        for (const auto& kv : large_free) {
            erase_ptr_final(kv.first);
            ::VirtualFree(kv.first, 0, MEM_RELEASE);
            freed_large += kv.second;
        }
        if (freed_large > 0) {
            cached_bytes_.fetch_sub(freed_large, std::memory_order_relaxed);
        }
    }

private:
    static constexpr size_t kPooledBit = static_cast<size_t>(1ULL << 63);

    struct alignas(64) Bucket {
        std::mutex         mtx;
        std::vector<void*> free_ptrs;
    };

    struct alignas(64) RegShard {
        std::mutex                        mtx;
        std::unordered_map<void*, size_t> active;
    };

    static inline size_t ptr_shard(void* p) noexcept {
        const uintptr_t v = reinterpret_cast<uintptr_t>(p) >> 12;
        return static_cast<size_t>((v ^ (v >> 7) ^ (v >> 14)) & (kNumShards - 1));
    }

    void register_ptr(void* p, size_t rounded) noexcept {
        RegShard& s = reg_[ptr_shard(p)];
        std::lock_guard<std::mutex> lk(s.mtx);
        s.active[p] = rounded;
    }

    // Fast path for recycled pool hits: flips kPooledBit off in-place (ZERO malloc/free!)
    void mark_in_use_ptr(void* p, size_t rounded) noexcept {
        RegShard& s = reg_[ptr_shard(p)];
        std::lock_guard<std::mutex> lk(s.mtx);
        auto it = s.active.find(p);
        if (it != s.active.end()) {
            it->second = rounded;
        } else {
            // Backwards-compatible with buffers pooled by earlier generations (Gen 0..13)
            s.active.emplace(p, rounded);
        }
    }

    // Marks node pooled in-place if recycling, or erases node if releasing to OS!
    bool try_mark_pooled_or_erase(
        void*   p,
        bool    pool_active,
        size_t  cur_bytes,
        size_t  cap_bytes,
        size_t& out_rounded,
        bool&   out_recycle,
        bool&   out_already_pooled
    ) noexcept {
        out_recycle        = false;
        out_already_pooled = false;
        RegShard& s = reg_[ptr_shard(p)];
        std::lock_guard<std::mutex> lk(s.mtx);
        auto it = s.active.find(p);
        if (it == s.active.end()) return false;
        if ((it->second & kPooledBit) != 0u) {
            out_already_pooled = true;
            return false; // guard against double-free on a still-pooled slab
        }
        const size_t rounded = it->second;
        out_rounded = rounded;
        if (pool_active && rounded >= kMinPoolBytes && rounded <= kMaxLargePoolBytes &&
            (cur_bytes + rounded <= cap_bytes)) {
            it->second  = rounded | kPooledBit;
            out_recycle = true;
            return true;
        }
        s.active.erase(it);
        return true;
    }

    void erase_ptr_final(void* p) noexcept {
        RegShard& s = reg_[ptr_shard(p)];
        std::lock_guard<std::mutex> lk(s.mtx);
        s.active.erase(p);
    }

    Bucket                                buckets_[kMaxPages];
    RegShard                              reg_[kNumShards];
    std::mutex                            large_mtx_;
    std::vector<std::pair<void*, size_t>> large_free_;
    std::atomic<size_t>                   budget_bytes_{ 384ULL * 1024ULL * 1024ULL };
    std::atomic<size_t>                   cached_bytes_{ 0 };
};

// ============================================================================
// ENGINE 26: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler
//            (replaces 0x14343AD50 — ~15.5% of animation playback!)
//
// Exact Win64 ABI verified at 0x14343AD50..0x14343C670:
//   void __fastcall ViewportNearestResample(
//       void*          dst_lock,          // rcx
//       const int32_t* dst_rect,          // rdx [x0, y0, x1, y1]
//       const int32_t* dst_offset,        // r8  [ox, oy]
//       void*          src_lock,          // r9
//       const double*  matrix6,           // [m00, m01, m02, m10, m11, m12]
//       const void*    bg_info,           // +0x08 rgb[3], +0x10 has_checker, +0x14 has_bg
//       int32_t        filter_size,       // box filter param (unused in pixel fetch)
//       int32_t        clamp_mode,        // 1 = clamp to src bounds
//       int32_t        half_pixel_center  // !=0 -> +0.5 before matrix
//   );
// ============================================================================
using ViewportNearestFn = void(__fastcall*)(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
);

// Exact match to stock 0x14343B022..0x14343B152 16.16 fixed-point conversion
inline int64_t csp_round_fp16(double x) noexcept {
    constexpr double kHalfLsb = 7.62939453125e-06; // 0.5 / 65536.0 (0x14463A4E8)
    const double adj = (x < 0.0) ? (x - kHalfLsb) : (x + kHalfLsb);
    return static_cast<int64_t>(adj * 65536.0);
}

// Exact match to stock 0x14343BAFE: ((fp + 0x80) >> 8) >> 8
inline int32_t csp_fp16_to_int(int64_t fp) noexcept {
    return static_cast<int32_t>((fp + 0x80) >> 8) >> 8;
}

// Exact match to CLIPStudioPaint.exe @ 0x143423690 (transparency checkerboard composite).
// Composites `checker_c0` / `checker_c1` behind any pixel with alpha < 255 and sets alpha = 0xFF.
// AVX2 fast-skip: skips 32-pixel opaque runs (all alpha == 0xFF) in ~2 cycles!
inline void apply_checkerboard_row_avx2(
    uint32_t*      dst_rgb,
    uint8_t*       dst_a,
    int32_t        count,
    int32_t        screen_x0,
    int32_t        screen_y,
    int32_t        checker_shift,
    const uint8_t  checker_c0[4],
    const uint8_t  checker_c1[4]
) noexcept {
    const int32_t sy_par = screen_y >> checker_shift;
    const __m256i all_ff = _mm256_set1_epi8(-1);

    int32_t x = 0;
    while (x < count) {
        // AVX2 fast-skip opaque 32-pixel spans (99% of pixels on documents with Paper!)
        if (x + 32 <= count) {
            const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_a + x));
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, all_ff)) == -1) {
                x += 32;
                continue;
            }
        }

        const int32_t end = (x + 32 <= count) ? (x + 32) : count;
        for (; x < end; ++x) {
            const uint8_t a = dst_a[x];
            if (a == 0xFFu) continue;
            const int32_t parity = (((screen_x0 + x) >> checker_shift) + sy_par) & 1;
            const uint8_t* cb = parity ? checker_c1 : checker_c0;
            auto* px = reinterpret_cast<uint8_t*>(dst_rgb + x);
            if (a == 0u) {
                px[0] = cb[0];
                px[1] = cb[1];
                px[2] = cb[2];
                dst_a[x] = 0xFFu;
            } else {
                // Exact match to 0x1434236ED..0x143423766: signed truncating integer division by 255
                const int32_t ai = static_cast<int32_t>(a);
                px[0] = static_cast<uint8_t>(static_cast<int32_t>(cb[0]) + ((static_cast<int32_t>(px[0]) - static_cast<int32_t>(cb[0])) * ai) / 255);
                px[1] = static_cast<uint8_t>(static_cast<int32_t>(cb[1]) + ((static_cast<int32_t>(px[1]) - static_cast<int32_t>(cb[1])) * ai) / 255);
                px[2] = static_cast<uint8_t>(static_cast<int32_t>(cb[2]) + ((static_cast<int32_t>(px[2]) - static_cast<int32_t>(cb[2])) * ai) / 255);
                dst_a[x] = 0xFFu;
            }
        }
    }
}

// ============================================================================
// ENGINE 49v2 (v3.7.47): Zero-Skip & Partial-Row Slab Zeroing + O(1) TileCleanClearTable
//
// Live Gen28 stack resolution proved:
//   - Timeline Pan zeroed 28.9 GB (113 MB/frame, 17.3% leaf CPU!) across
//     fill_rect_mt (31%), draw_overlay_int_line_fast (17%), GDITextTurboCache (19%)
//   - Zoom & Rotate zeroed 3.0-3.6 GB (86.3% inside TurboViewportNearestAVX2!)
//   - ClearRect memset 19.2 MB/frame (13.3% Zoom, 10.4% Rotate) on 90% already-clean tiles!
// ============================================================================
inline std::atomic<uint64_t> g_diag_slab_zero_calls{0};
inline std::atomic<uint64_t> g_diag_slab_zero_bytes{0};
inline std::atomic<uint32_t> g_diag_slab_last_blk{0};
inline std::atomic<uint64_t> g_diag_slab_skip_calls{0};
inline std::atomic<uint64_t> g_diag_slab_saved_bytes{0};

// Thread-local hint from verified full-overwrite / partial-height callers into tile_slab_lock_slot_nt_zero:
//   mode == 0: normal full zero
//   mode == 1: skip zero completely iff block_size == expected_blk (caller overwrites 100% of valid pixels!)
//   mode == 2: zero ONLY valid_rows rows of Alpha (256B/row) + RGB (1024B/row) when block_size == expected_blk
inline thread_local uint8_t  tl_slab_zero_mode         = 0;
inline thread_local uint32_t tl_slab_zero_expected_blk = 0;
inline thread_local uint32_t tl_slab_zero_valid_rows   = 0;
inline thread_local bool     tl_slab_zero_was_skipped  = false;
inline thread_local void*    tl_slab_zero_skipped_ptr  = nullptr;
inline thread_local uint32_t tl_slab_zero_skipped_blk  = 0;

struct ScopedSkipSlabZero {
    uint8_t  prev_mode;
    uint32_t prev_blk;
    uint32_t prev_rows;
    bool     active;

    explicit ScopedSkipSlabZero(uint32_t expected_blk, bool enable = true) noexcept
        : prev_mode(tl_slab_zero_mode)
        , prev_blk(tl_slab_zero_expected_blk)
        , prev_rows(tl_slab_zero_valid_rows)
        , active(enable)
    {
        tl_slab_zero_was_skipped = false;
        tl_slab_zero_skipped_ptr = nullptr;
        tl_slab_zero_skipped_blk = 0;
        if (enable) {
            tl_slab_zero_mode         = 1;
            tl_slab_zero_expected_blk = expected_blk;
            tl_slab_zero_valid_rows   = 0;
        }
    }

    ~ScopedSkipSlabZero() noexcept {
        tl_slab_zero_mode         = prev_mode;
        tl_slab_zero_expected_blk = prev_blk;
        tl_slab_zero_valid_rows   = prev_rows;
    }

    static inline void restore_zero_if_skipped() noexcept {
        if (tl_slab_zero_was_skipped && tl_slab_zero_skipped_ptr && tl_slab_zero_skipped_blk > 0) {
            zero_memory_avx2(tl_slab_zero_skipped_ptr, tl_slab_zero_skipped_blk);
            tl_slab_zero_was_skipped = false;
            tl_slab_zero_skipped_ptr = nullptr;
            tl_slab_zero_skipped_blk = 0;
        }
    }
};

struct ScopedPartialRowSlabZero {
    uint8_t  prev_mode;
    uint32_t prev_blk;
    uint32_t prev_rows;

    ScopedPartialRowSlabZero(uint32_t expected_blk, uint32_t valid_rows, bool enable = true) noexcept
        : prev_mode(tl_slab_zero_mode)
        , prev_blk(tl_slab_zero_expected_blk)
        , prev_rows(tl_slab_zero_valid_rows)
    {
        if (enable && valid_rows > 0 && valid_rows < 256u) {
            tl_slab_zero_mode         = 2;
            tl_slab_zero_expected_blk = expected_blk;
            tl_slab_zero_valid_rows   = valid_rows;
        }
    }

    ~ScopedPartialRowSlabZero() noexcept {
        tl_slab_zero_mode         = prev_mode;
        tl_slab_zero_expected_blk = prev_blk;
        tl_slab_zero_valid_rows   = prev_rows;
    }
};

// Direct O(1) TileEntry* lookup verified bit-exact to PWOffscreen::IsTileAllocated (0x143454000):
//   tidx = (y >> [off+0xCC]) * [off+0x90] + (x >> [off+0xC8])
//   TileEntry* te = [off+0x100] + tidx * 0x48; allocated iff *(uint64_t*)(te + 0x38) != 0.
inline uint8_t* get_tile_entry_inline(const void* offscreen, int32_t x, int32_t y) noexcept {
    if (!offscreen || x < 0 || y < 0) return nullptr;
    const auto* o = reinterpret_cast<const uint8_t*>(offscreen);
    const int32_t ow = *reinterpret_cast<const int32_t*>(o + 0x60);
    const int32_t oh = *reinterpret_cast<const int32_t*>(o + 0x64);
    if (x >= ow || y >= oh) return nullptr;
    const int32_t w_sh    = *reinterpret_cast<const int32_t*>(o + 0xC8);
    const int32_t h_sh    = *reinterpret_cast<const int32_t*>(o + 0xCC);
    const int32_t tiles_x = *reinterpret_cast<const int32_t*>(o + 0x90);
    if (w_sh <= 0 || w_sh > 16 || h_sh <= 0 || h_sh > 16 || tiles_x <= 0) return nullptr;
    const int32_t tidx = (y >> h_sh) * tiles_x + (x >> w_sh);
    if (tidx < 0) return nullptr;
    uint8_t* const beg = *reinterpret_cast<uint8_t* const*>(o + 0x100);
    uint8_t* const end = *reinterpret_cast<uint8_t* const*>(o + 0x108);
    if (!beg || end <= beg) return nullptr;
    const size_t byte_off = static_cast<size_t>(tidx) * 0x48u;
    if (byte_off + 0x48u > static_cast<size_t>(end - beg)) return nullptr;
    return beg + byte_off;
}

// Engine 39v4 (v3.7.47): Lock-free direct-mapped Clean-Clear Tile Table (16,384 buckets).
// Linearizable with CSP's per-tile RW lock: mark_clean() and invalidate() both run INSIDE
// detour_tile_unlock_write(te) BEFORE g_fn_rw_unlock(te + 0x28) releases the exclusive lock!
inline thread_local uint8_t* tl_clean_clear_te    = nullptr;
inline thread_local uint8_t  tl_clean_clear_alpha = 0;
inline thread_local uint8_t  tl_clean_clear_flags = 0; // bit0=do_a, bit1=do_c (rgb==0xFF)

class TileCleanClearTable {
public:
    static constexpr size_t kBuckets = 2048u;
    static constexpr size_t kMask    = kBuckets - 1u;

    struct Bucket {
        std::atomic<uint32_t> lock{0};
        uint8_t               alpha = 0;
        uint8_t               flags = 0; // bit0=alpha_clean, bit1=rgb_ff_clean
        uint16_t              pad   = 0;
        uintptr_t             te      = 0;
        uintptr_t             tb_ptr  = 0;
        uintptr_t             tb_ctrl = 0;
    };

    static inline size_t hash_te(const void* te) noexcept {
        uintptr_t v = reinterpret_cast<uintptr_t>(te);
        v = (v >> 6) ^ (v >> 13) ^ (v >> 21);
        return static_cast<size_t>(v) & kMask;
    }

    inline void mark_clean(const void* te, uintptr_t tb_ptr, uintptr_t tb_ctrl,
                           uint8_t alpha, uint8_t flags) noexcept {
        if (!te || !tb_ptr || !tb_ctrl || flags == 0u) return;
        const size_t h = hash_te(te);
        Bucket& b = buckets_[h];
        uint32_t exp = 0;
        if (!b.lock.compare_exchange_strong(exp, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
            return;
        }
        const bool was_empty = (b.te == 0u);
        b.te      = reinterpret_cast<uintptr_t>(te);
        b.tb_ptr  = tb_ptr;
        b.tb_ctrl = tb_ctrl;
        b.alpha   = alpha;
        b.flags   = flags;
        present_[h >> 6].fetch_or(1ULL << (h & 63u), std::memory_order_release);
        if (was_empty) {
            active_count_.fetch_add(1, std::memory_order_relaxed);
        }
        b.lock.store(0u, std::memory_order_release);
    }

    // L1D-hot (256-byte bitset + active_count) invalidation: ~0.5ns miss, NEVER misses a real write!
    inline void invalidate(const void* te) noexcept {
        if (!te || active_count_.load(std::memory_order_relaxed) == 0u) return;
        const size_t h = hash_te(te);
        if ((present_[h >> 6].load(std::memory_order_acquire) & (1ULL << (h & 63u))) == 0ULL) {
            return;
        }
        const uintptr_t key = reinterpret_cast<uintptr_t>(te);
        Bucket& b = buckets_[h];
        if (b.lock.load(std::memory_order_acquire) == 0u && b.te != key) {
            return;
        }
        while (b.lock.exchange(1u, std::memory_order_acquire) != 0u) {
            _mm_pause();
        }
        if (b.te == key) {
            b.te      = 0;
            b.tb_ptr  = 0;
            b.tb_ctrl = 0;
            b.flags   = 0;
            present_[h >> 6].fetch_and(~(1ULL << (h & 63u)), std::memory_order_release);
            active_count_.fetch_sub(1, std::memory_order_relaxed);
        }
        b.lock.store(0u, std::memory_order_release);
    }

    inline bool is_clean(const void* te, uintptr_t tb_ptr, uintptr_t tb_ctrl,
                         uint8_t req_alpha, uint8_t req_flags) const noexcept {
        if (!te || !tb_ptr || !tb_ctrl || req_flags == 0u) return false;
        const size_t h = hash_te(te);
        if ((present_[h >> 6].load(std::memory_order_acquire) & (1ULL << (h & 63u))) == 0ULL) {
            return false;
        }
        const uintptr_t key = reinterpret_cast<uintptr_t>(te);
        const Bucket& b = buckets_[h];
        uint32_t exp = 0;
        if (!const_cast<Bucket&>(b).lock.compare_exchange_strong(
                exp, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
            return false;
        }
        const bool ok = (b.te == key && b.tb_ptr == tb_ptr && b.tb_ctrl == tb_ctrl &&
                         (b.flags & req_flags) == req_flags &&
                         (((req_flags & 1u) == 0u) || b.alpha == req_alpha));
        const_cast<Bucket&>(b).lock.store(0u, std::memory_order_release);
        return ok;
    }

    inline void clear_all() noexcept {
        for (size_t i = 0; i < kBuckets; ++i) {
            Bucket& b = buckets_[i];
            while (b.lock.exchange(1u, std::memory_order_acquire) != 0u) _mm_pause();
            b.te = 0; b.tb_ptr = 0; b.tb_ctrl = 0; b.flags = 0;
            b.lock.store(0u, std::memory_order_release);
        }
        for (size_t i = 0; i < (kBuckets / 64u); ++i) {
            present_[i].store(0ULL, std::memory_order_release);
        }
        active_count_.store(0, std::memory_order_release);
    }

    std::atomic<uint64_t> clear_skips{0};
    std::atomic<uint64_t> comp_skips{0};

private:
    std::atomic<uint64_t> active_count_{0};
    std::atomic<uint64_t> present_[kBuckets / 64u]{}; // 256 bytes total -> permanently L1D-hot!
    Bucket                buckets_[kBuckets]{};
};

inline TileCleanClearTable g_tile_clean_table;

// Bit-exact AVX2 out-of-bounds background span fill:
//   zero_init == false: preserves byte 3 identically to stock 0x14343B590!
//   zero_init == true:  skips RMW load (bit-exact to (0 & 0xFF000000) | bg24 on uninitialized tile!)
inline void fill_bg_span_avx2(
    uint32_t* __restrict dst_rgb,
    uint8_t*  __restrict dst_a,
    int32_t              count,
    uint32_t             bg_px,
    bool                 zero_init = false
) noexcept {
    if (count <= 0) return;
    std::memset(dst_a, 0xFF, static_cast<size_t>(count));
    const uint32_t bg24 = bg_px & 0x00FFFFFFu;
    int32_t i = 0;
    if (zero_init) {
        if (count >= 8) {
            const __m256i vbg = _mm256_set1_epi32(static_cast<int32_t>(bg24));
            for (; i + 32 <= count; i += 32) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i +  0), vbg);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i +  8), vbg);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i + 16), vbg);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i + 24), vbg);
            }
            for (; i + 8 <= count; i += 8) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), vbg);
            }
        }
        for (; i < count; ++i) dst_rgb[i] = bg24;
        return;
    }
    if (count >= 8) {
        const __m256i vmask = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
        const __m256i vbg   = _mm256_set1_epi32(static_cast<int32_t>(bg24));
        for (; i + 8 <= count; i += 8) {
            const __m256i cur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_rgb + i));
            const __m256i out = _mm256_or_si256(_mm256_and_si256(cur, vmask), vbg);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), out);
        }
    }
    for (; i < count; ++i) {
        dst_rgb[i] = (dst_rgb[i] & 0xFF000000u) | bg24;
    }
}

// Pure standalone inner-run kernel (unit-testable bit-exact against scalar reference!)
// All `count` pixels are guaranteed to lie inside the SAME 256x256 source tile!
inline void nearest_tile_run_avx2(
    uint32_t* __restrict       dst_rgb,
    uint8_t*  __restrict       dst_a,
    const uint32_t* __restrict tile_rgb,
    const uint8_t*  __restrict tile_a,
    int64_t                    u,
    int64_t                    v,
    int64_t                    du_x,
    int64_t                    dv_x,
    int32_t                    count,
    bool                       zero_sparse_rgb = false
) noexcept {
    if (!tile_a || !tile_rgb) {
        // Exact match to 0x14343B503: sparse empty source tile -> alpha = 0
        // When destination tile skipped zeroing (zero_sparse_rgb), zero dst_rgb too for 100% bit-exactness!
        std::memset(dst_a, 0, static_cast<size_t>(count));
        if (zero_sparse_rgb) {
            std::memset(dst_rgb, 0, static_cast<size_t>(count) * 4u);
        }
        return;
    }

    // Ultra-fast 1:1 unscaled, unrotated direct tile span copy (common at 100% zoom!)
    if (du_x == 65536 && dv_x == 0) {
        const uint32_t sx0 = static_cast<uint32_t>(csp_fp16_to_int(u)) & 0xFFu;
        const uint32_t sy0 = static_cast<uint32_t>(csp_fp16_to_int(v)) & 0xFFu;
        const size_t   idx = (static_cast<size_t>(sy0) << 8) | sx0;
        std::memcpy(dst_rgb, tile_rgb + idx, static_cast<size_t>(count) * 4u);
        std::memcpy(dst_a,   tile_a   + idx, static_cast<size_t>(count));
        return;
    }

    int32_t i = 0;

    // Engine 26v5 (v3.7.47): Zero-spill 4x-unrolled pure GPR horizontal-row loop (dv_x == 0, zoom/pan!).
    // Single `u0` induction register + packed 32-bit alpha store eliminates MSVC stack spills seen in Gen28!
    if (dv_x == 0 && count >= 4) {
        const uint32_t sy0 = static_cast<uint32_t>(csp_fp16_to_int(v)) & 0xFFu;
        const uint32_t* __restrict row_rgb = tile_rgb + (static_cast<size_t>(sy0) << 8);
        const uint8_t*  __restrict row_a   = tile_a   + (static_cast<size_t>(sy0) << 8);
        const int64_t base_tx = static_cast<int64_t>(csp_fp16_to_int(u) & ~255) << 16;
        const int64_t lu0 = (u - base_tx) + 0x80;
        const int64_t lu_end = lu0 + static_cast<int64_t>(count - 1) * du_x;
        if (lu0 >= 0 && lu0 < (256LL << 16) && lu_end >= 0 && lu_end < (256LL << 16) &&
            du_x > -0x40000000LL && du_x < 0x40000000LL) {
            const uint32_t dux  = static_cast<uint32_t>(static_cast<int32_t>(du_x));
            const uint32_t dux2 = dux * 2u;
            const uint32_t dux3 = dux * 3u;
            const uint32_t dux4 = dux * 4u;
            uint32_t u0 = static_cast<uint32_t>(lu0);
            for (; i + 4 <= count; i += 4) {
                const uint32_t x0 = (u0 >> 16) & 0xFFu;
                const uint32_t x1 = ((u0 + dux)  >> 16) & 0xFFu;
                const uint32_t x2 = ((u0 + dux2) >> 16) & 0xFFu;
                const uint32_t x3 = ((u0 + dux3) >> 16) & 0xFFu;
                dst_rgb[i + 0] = row_rgb[x0];
                dst_rgb[i + 1] = row_rgb[x1];
                dst_rgb[i + 2] = row_rgb[x2];
                dst_rgb[i + 3] = row_rgb[x3];
                const uint32_t a4 = static_cast<uint32_t>(row_a[x0])
                                  | (static_cast<uint32_t>(row_a[x1]) << 8)
                                  | (static_cast<uint32_t>(row_a[x2]) << 16)
                                  | (static_cast<uint32_t>(row_a[x3]) << 24);
                std::memcpy(dst_a + i, &a4, 4);
                u0 += dux4;
            }
            for (; i < count; ++i) {
                const uint32_t sx = (u0 >> 16) & 0xFFu;
                dst_rgb[i] = row_rgb[sx];
                dst_a[i]   = row_a[sx];
                u0 += dux;
            }
            return;
        }
    }

    // Engine 26v6 (v3.7.48): True Zero-Spill AVX2 8-px/iter _mm256_i32gather_epi32 rotated gather (dv_x != 0)!
    // Eliminates the 8 stack-spill loads per 4px seen in Gen 30's scalar GPR loop (24.8% of Rotate WM_PAINT!).
    if (count >= 8) {
        const int64_t base_tx = static_cast<int64_t>(csp_fp16_to_int(u) & ~255) << 16;
        const int64_t base_ty = static_cast<int64_t>(csp_fp16_to_int(v) & ~255) << 16;
        const int64_t lu0 = (u - base_tx) + 0x80;
        const int64_t lv0 = (v - base_ty) + 0x80;

        const int64_t lu_end = lu0 + static_cast<int64_t>(count - 1) * du_x;
        const int64_t lv_end = lv0 + static_cast<int64_t>(count - 1) * dv_x;
        if (lu0 >= 0 && lu0 < (256LL << 16) && lu_end >= 0 && lu_end < (256LL << 16) &&
            lv0 >= 0 && lv0 < (256LL << 16) && lv_end >= 0 && lv_end < (256LL << 16) &&
            du_x > -0x10000000LL && du_x < 0x10000000LL &&
            dv_x > -0x10000000LL && dv_x < 0x10000000LL) {

            const int32_t dux = static_cast<int32_t>(du_x);
            const int32_t dvx = static_cast<int32_t>(dv_x);
            const int32_t u0i = static_cast<int32_t>(lu0);
            const int32_t v0i = static_cast<int32_t>(lv0);
            __m256i vu = _mm256_setr_epi32(
                u0i, u0i + dux, u0i + dux * 2, u0i + dux * 3,
                u0i + dux * 4, u0i + dux * 5, u0i + dux * 6, u0i + dux * 7);
            __m256i vv = _mm256_setr_epi32(
                v0i, v0i + dvx, v0i + dvx * 2, v0i + dvx * 3,
                v0i + dvx * 4, v0i + dvx * 5, v0i + dvx * 6, v0i + dvx * 7);
            const __m256i vdu8 = _mm256_set1_epi32(dux * 8);
            const __m256i vdv8 = _mm256_set1_epi32(dvx * 8);
            const __m256i vff  = _mm256_set1_epi32(0xFF);
            const __m256i vshuf_a = _mm256_setr_epi8(
                0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

            const auto* rgb_i32 = reinterpret_cast<const int32_t*>(tile_rgb);
            const bool safe_a_gather = ((lv0 >> 16) < 255) && ((lv_end >> 16) < 255);
            if (safe_a_gather) {
                const auto* a_i32 = reinterpret_cast<const int32_t*>(tile_a);
                for (; i + 8 <= count; i += 8) {
                    const __m256i sx = _mm256_and_si256(_mm256_srli_epi32(vu, 16), vff);
                    const __m256i sy = _mm256_and_si256(_mm256_srli_epi32(vv, 16), vff);
                    const __m256i vidx = _mm256_or_si256(_mm256_slli_epi32(sy, 8), sx);
                    const __m256i grgb = _mm256_i32gather_epi32(rgb_i32, vidx, 4);
                    const __m256i ga   = _mm256_i32gather_epi32(a_i32,   vidx, 1);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), grgb);
                    const __m256i gap = _mm256_shuffle_epi8(ga, vshuf_a);
                    const uint32_t a_lo = static_cast<uint32_t>(_mm256_cvtsi256_si32(gap));
                    const uint32_t a_hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(gap, 1)));
                    std::memcpy(dst_a + i + 0, &a_lo, 4);
                    std::memcpy(dst_a + i + 4, &a_hi, 4);
                    vu = _mm256_add_epi32(vu, vdu8);
                    vv = _mm256_add_epi32(vv, vdv8);
                }
            } else {
                alignas(32) uint32_t idxs[8];
                for (; i + 8 <= count; i += 8) {
                    const __m256i sx = _mm256_and_si256(_mm256_srli_epi32(vu, 16), vff);
                    const __m256i sy = _mm256_and_si256(_mm256_srli_epi32(vv, 16), vff);
                    const __m256i vidx = _mm256_or_si256(_mm256_slli_epi32(sy, 8), sx);
                    const __m256i grgb = _mm256_i32gather_epi32(rgb_i32, vidx, 4);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), grgb);
                    _mm256_store_si256(reinterpret_cast<__m256i*>(idxs), vidx);
                    for (int k = 0; k < 8; ++k) dst_a[i + k] = tile_a[idxs[k]];
                    vu = _mm256_add_epi32(vu, vdu8);
                    vv = _mm256_add_epi32(vv, vdv8);
                }
            }
            uint32_t u0 = static_cast<uint32_t>(lu0 + static_cast<int64_t>(i) * du_x);
            uint32_t v0 = static_cast<uint32_t>(lv0 + static_cast<int64_t>(i) * dv_x);
            const uint32_t dux_u = static_cast<uint32_t>(dux);
            const uint32_t dvx_u = static_cast<uint32_t>(dvx);
            for (; i < count; ++i) {
                const uint32_t idx = (((v0 >> 16) & 0xFFu) << 8) | ((u0 >> 16) & 0xFFu);
                dst_rgb[i] = tile_rgb[idx];
                dst_a[i]   = tile_a[idx];
                u0 += dux_u; v0 += dvx_u;
            }
            return;
        }
    }

    for (; i < count; ++i) {
        const uint32_t sx = static_cast<uint32_t>(csp_fp16_to_int(u)) & 0xFFu;
        const uint32_t sy = static_cast<uint32_t>(csp_fp16_to_int(v)) & 0xFFu;
        const uint32_t idx = (sy << 8) | sx;
        dst_rgb[i] = tile_rgb[idx];
        dst_a[i]   = tile_a[idx];
        u += du_x;
        v += dv_x;
    }
}

// Compute how many consecutive pixels (1..max_n) starting at fp16 `p` with step `dp`
// remain inside the same integer interval `[lo, hi]` (inclusive).
inline int32_t max_steps_in_range(int64_t p, int64_t dp, int32_t lo, int32_t hi, int32_t max_n) noexcept {
    if (dp == 0 || max_n <= 1) return max_n;
    const int64_t p_bias = p + 0x80;
    if (dp > 0) {
        // Upper limit: ((p_bias + k * dp) >> 16) <= hi  <=>  p_bias + k * dp < ((hi + 1) << 16)
        const int64_t limit = (static_cast<int64_t>(hi) + 1LL) << 16;
        const int64_t rem = limit - 1LL - p_bias;
        if (rem < 0) return 1;
        const int64_t k = rem / dp + 1LL;
        return (k < static_cast<int64_t>(max_n)) ? static_cast<int32_t>(k) : max_n;
    } else {
        // Lower limit: ((p_bias + k * dp) >> 16) >= lo  <=>  p_bias + k * dp >= (lo << 16)
        const int64_t limit = static_cast<int64_t>(lo) << 16;
        const int64_t rem = p_bias - limit;
        if (rem < 0) return 1;
        const int64_t k = rem / (-dp) + 1LL;
        return (k < static_cast<int64_t>(max_n)) ? static_cast<int32_t>(k) : max_n;
    }
}

class TurboViewportNearestAVX2 {
public:
    static uint8_t* __fastcall inline_rgb_ptr(void* a) {
        return a ? *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60) : nullptr;
    }
    static uint8_t* __fastcall inline_alpha_ptr(void* a) {
        return a ? *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58) : nullptr;
    }
    static int32_t __fastcall inline_rgb_stride(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x98) : 0;
    }
    static int32_t __fastcall inline_alpha_stride(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0) : 0;
    }
    static int32_t __fastcall inline_rgb_bpp(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x94) : 0;
    }
    static int32_t __fastcall inline_alpha_bpp(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C) : 0;
    }
    static uint8_t* __fastcall inline_get_off(void* a) {
        return a ? *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x00) : nullptr;
    }
    static int32_t __fastcall inline_tile_idx(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x48) : -1;
    }
    static int32_t __fastcall inline_off_w(void* o) {
        return o ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x60) : 0;
    }
    static int32_t __fastcall inline_off_h(void* o) {
        return o ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x64) : 0;
    }
    static int32_t __fastcall inline_off_tiles_x(void* o) {
        return o ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x90) : 0;
    }

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_lock_seek_     = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_       = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        if (!fn_rgb_ptr_) fn_rgb_ptr_ = &inline_rgb_ptr;
        fn_alpha_ptr_     = &inline_alpha_ptr;
        fn_rgb_stride_    = &inline_rgb_stride;
        fn_alpha_stride_  = &inline_alpha_stride;
        fn_rgb_bpp_       = &inline_rgb_bpp;
        fn_alpha_bpp_     = &inline_alpha_bpp;
        fn_lock_get_off_  = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetOffscreen");
        if (!fn_lock_get_off_) fn_lock_get_off_ = &inline_get_off;
        fn_lock_tile_idx_ = &inline_tile_idx;
        fn_off_w_         = &inline_off_w;
        fn_off_h_         = &inline_off_h;
        fn_off_tiles_x_   = &inline_off_tiles_x;
        fn_te_lock_read_  = g_sym_table.helper_fn<Ptr1Fn>("TileEntry::LockRead");
        fn_te_unlock_read_= g_sym_table.helper_fn<Void1Fn>("TileEntry::UnlockRead");
    }

    bool try_run(
        void*          dst_lock,
        const int32_t* dst_rect,
        const int32_t* dst_offset,
        void*          src_lock,
        const double*  matrix6,
        const void*    bg_info,
        int32_t        clamp_mode,
        int32_t        half_pixel_center,
        TurboStats&    stats,
        bool           track
    ) const noexcept {
        auto reject = [&](uint32_t bit) noexcept -> bool {
            if (track) {
                stats.viewport_nearest_fallbacks.fetch_add(1, std::memory_order_relaxed);
                stats.viewport_nearest_reject_mask.fetch_or(bit, std::memory_order_relaxed);
            }
            return false;
        };

        if (!dst_lock || !dst_rect || !dst_offset || !src_lock || !matrix6) return reject(1u << 0);

        bool    has_checker   = false;
        int32_t checker_shift = 3;
        uint8_t checker_c0[4]{};
        uint8_t checker_c1[4]{};
        bool    has_bg        = false;
        uint32_t bg_px        = 0;
        if (bg_info) {
            const auto* bg = reinterpret_cast<const uint8_t*>(bg_info);
            if (*reinterpret_cast<const int32_t*>(bg + 0x10) != 0) {
                has_checker   = true;
                checker_shift = *reinterpret_cast<const int32_t*>(bg + 0x0C);
                if (checker_shift < 0 || checker_shift > 16) return reject(1u << 4);
                std::memcpy(checker_c0, bg + 0x00, 4);
                std::memcpy(checker_c1, bg + 0x04, 4);
            }
            if (*reinterpret_cast<const int32_t*>(bg + 0x14) != 0) {
                has_bg = true;
                bg_px = static_cast<uint32_t>(bg[8])
                      | (static_cast<uint32_t>(bg[9]) << 8)
                      | (static_cast<uint32_t>(bg[10]) << 16);
            }
        }

        const int32_t x0 = dst_rect[0];
        const int32_t y0 = dst_rect[1];
        const int32_t w  = dst_rect[2] - x0;
        const int32_t h  = dst_rect[3] - y0;
        if (w <= 0 || h <= 0) return true;

        const auto* src_off = reinterpret_cast<const uint8_t*>(fn_lock_get_off_(src_lock));
        if (!src_off) return reject(1u << 1);

        // Require standard 256x256 tile shift (w_sh == 8 && h_sh == 8)
        const int32_t w_sh = *reinterpret_cast<const int32_t*>(src_off + 0xC8);
        const int32_t h_sh = *reinterpret_cast<const int32_t*>(src_off + 0xCC);
        if (w_sh != 8 || h_sh != 8) return reject(1u << 2);

        const int32_t src_w         = fn_off_w_(const_cast<uint8_t*>(src_off));
        const int32_t src_h         = fn_off_h_(const_cast<uint8_t*>(src_off));
        const int32_t src_tiles_x   = fn_off_tiles_x_(const_cast<uint8_t*>(src_off));
        if (src_w <= 0 || src_h <= 0 || src_tiles_x <= 0) return reject(1u << 3);

        // Compute exact 16.16 fixed-point affine parameters matching 0x14343AF34..0x14343B152
        const double off = (half_pixel_center != 0) ? 0.5 : 0.0;
        const double dx0 = static_cast<double>(x0) + off;
        const double dy0 = static_cast<double>(y0) + off;
        const double m00 = matrix6[0], m01 = matrix6[1], m02 = matrix6[2];
        const double m10 = matrix6[3], m11 = matrix6[4], m12 = matrix6[5];

        const double u_start = m00 * dx0 + m01 * dy0 + m02;
        const double v_start = m10 * dx0 + m11 * dy0 + m12;
        const double u_x1    = m00 * (dx0 + 1.0) + m01 * dy0 + m02;
        const double v_x1    = m10 * (dx0 + 1.0) + m11 * dy0 + m12;
        const double u_y1    = m00 * dx0 + m01 * (dy0 + 1.0) + m02;
        const double v_y1    = m10 * dx0 + m11 * (dy0 + 1.0) + m12;

        const int64_t u0   = csp_round_fp16(u_start);
        const int64_t v0   = csp_round_fp16(v_start);
        const int64_t du_x = csp_round_fp16(u_x1 - u_start);
        const int64_t dv_x = csp_round_fp16(v_x1 - v_start);
        const int64_t du_y = csp_round_fp16(u_y1 - u_start);
        const int64_t dv_y = csp_round_fp16(v_y1 - v_start);

        // Check all 4 corners of the stepped fixed-point quad!
        // When all 4 corners are strictly inside [0, src_w) x [0, src_h), EVERY pixel is
        // guaranteed in-bounds -> checkerboard & out-of-bounds bg are NEVER even read!
        const int64_t wm1 = static_cast<int64_t>(w - 1);
        const int64_t hm1 = static_cast<int64_t>(h - 1);
        const int32_t cx[4] = {
            csp_fp16_to_int(u0),
            csp_fp16_to_int(u0 + wm1 * du_x),
            csp_fp16_to_int(u0 + hm1 * du_y),
            csp_fp16_to_int(u0 + wm1 * du_x + hm1 * du_y),
        };
        const int32_t cy[4] = {
            csp_fp16_to_int(v0),
            csp_fp16_to_int(v0 + wm1 * dv_x),
            csp_fp16_to_int(v0 + hm1 * dv_y),
            csp_fp16_to_int(v0 + wm1 * dv_x + hm1 * dv_y),
        };

        bool all_in_bounds = true;
        for (int c = 0; c < 4; ++c) {
            if (cx[c] < 0 || cx[c] >= src_w || cy[c] < 0 || cy[c] >= src_h) {
                all_in_bounds = false;
                break;
            }
        }
        if (!all_in_bounds) {
            if (!has_bg && clamp_mode == 0) return reject(1u << 5);
        }

        // Verify source offscreen pixel format (4B RGB + 1B Alpha) BEFORE touching dst_lock!
        // Note: on a sparse empty source tile, fn_alpha_ptr_ is nullptr and lock strides may be 0,
        // so only check tile strides when the probed tile is non-sparse!
        int32_t probe_sx = cx[0];
        int32_t probe_sy = cy[0];
        if (probe_sx < 0) probe_sx = 0; else if (probe_sx >= src_w) probe_sx = src_w - 1;
        if (probe_sy < 0) probe_sy = 0; else if (probe_sy >= src_h) probe_sy = src_h - 1;
        fn_lock_seek_(src_lock, probe_sx & ~255, probe_sy & ~255);
        const uint32_t* probe_rgb = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
        const uint8_t*  probe_a   = fn_alpha_ptr_(src_lock);
        if (fn_rgb_bpp_(src_lock) != 4 || fn_alpha_bpp_(src_lock) != 1) {
            return reject(1u << 6);
        }
        if (probe_a && (fn_rgb_stride_(src_lock) != 1024 || fn_alpha_stride_(src_lock) != 256)) {
            return reject(1u << 6);
        }

        // Seek dst_lock once (matches stock 0x14343AED2); guard single destination tile bounds!
        // Engine 49v2: When overwriting a full 256x256 tile (or full valid area of an edge tile),
        // skip the redundant 320 KB zero inside TileSlabBlock::LockSlot (86.3% of Zoom/Rotate slab zeros!).
        const int32_t d_lx = dst_offset[0] + x0;
        const int32_t d_ly = dst_offset[1] + y0;
        if (((d_lx & 255) + w) > 256 || ((d_ly & 255) + h) > 256) return reject(1u << 8);
        const auto* dst_off = reinterpret_cast<const uint8_t*>(fn_lock_get_off_(dst_lock));
        const int32_t dst_off_w = dst_off ? fn_off_w_(const_cast<uint8_t*>(dst_off)) : 0;
        const int32_t dst_off_h = dst_off ? fn_off_h_(const_cast<uint8_t*>(dst_off)) : 0;
        const int32_t dst_valid_w = (dst_off_w > (d_lx & ~255)) ? std::min<int32_t>(256, dst_off_w - (d_lx & ~255)) : 256;
        const int32_t dst_valid_h = (dst_off_h > (d_ly & ~255)) ? std::min<int32_t>(256, dst_off_h - (d_ly & ~255)) : 256;
        const bool full_tile_overwrite =
            ((d_lx & 255) == 0 && (d_ly & 255) == 0 && w == dst_valid_w && h == dst_valid_h);

        bool zero_skipped = false;
        {
            ScopedSkipSlabZero skip_zero(327680u, full_tile_overwrite);
            fn_lock_seek_(dst_lock, d_lx, d_ly);
            zero_skipped = tl_slab_zero_was_skipped;
            auto* probe_dr = fn_rgb_ptr_(dst_lock);
            auto* probe_da = fn_alpha_ptr_(dst_lock);
            if (!probe_dr || !probe_da || fn_rgb_bpp_(dst_lock) != 4 || fn_alpha_bpp_(dst_lock) != 1) {
                ScopedSkipSlabZero::restore_zero_if_skipped();
                return reject(1u << 7);
            }
        }
        auto* dst_rgb0 = fn_rgb_ptr_(dst_lock);
        auto* dst_a0   = fn_alpha_ptr_(dst_lock);
        const int32_t dst_rstr = fn_rgb_stride_(dst_lock);
        const int32_t dst_astr = fn_alpha_stride_(dst_lock);

        // Engine 26v3 (v3.5.4): All-Out-Of-Bounds Tile Instant AVX2 Background Fill!
        // Since the affine transform is linear, if all 4 corners lie strictly on the same
        // outside half-plane (all <0 or all >=src_w/src_h), EVERY pixel in the tile is OOB!
        // Skips 65,536 scalar iterations AND skips checkerboard pass (all alpha == 0xFF)!
        if (!all_in_bounds && clamp_mode != 1 && has_bg) {
            const bool all_left  = (cx[0] < 0 && cx[1] < 0 && cx[2] < 0 && cx[3] < 0);
            const bool all_right = (cx[0] >= src_w && cx[1] >= src_w && cx[2] >= src_w && cx[3] >= src_w);
            const bool all_top   = (cy[0] < 0 && cy[1] < 0 && cy[2] < 0 && cy[3] < 0);
            const bool all_bot   = (cy[0] >= src_h && cy[1] >= src_h && cy[2] >= src_h && cy[3] >= src_h);
            if (all_left || all_right || all_top || all_bot) {
                for (int32_t y = 0; y < h; ++y) {
                    auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
                    auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;
                    fill_bg_span_avx2(dr, da, w, bg_px, zero_skipped);
                }
                if (track) {
                    stats.viewport_nearest_calls.fetch_add(1, std::memory_order_relaxed);
                    stats.viewport_nearest_oob_tiles.fetch_add(1, std::memory_order_relaxed);
                    stats.viewport_nearest_pixels.fetch_add(
                        static_cast<uint64_t>(w) * static_cast<uint64_t>(h),
                        std::memory_order_relaxed
                    );
                }
                return true;
            }
        }

        int32_t         cached_tile_idx = (probe_sy >> 8) * src_tiles_x + (probe_sx >> 8);
        const uint32_t* cached_rgb      = probe_rgb;
        const uint8_t*  cached_a        = probe_a;

        // Engine 26v6 (v3.7.48): Direct <=16 Source-Tile Read Pre-Lock Cache for Rotated Viewports!
        // During Rotate (dv_x != 0), each horizontal scanline crosses 2-4 source tiles -> 256 rows
        // previously called TileAcc::Seek ~600 times per dst tile (15% of Rotate WM_PAINT!).
        // Pre-locking the bounding grid of <=16 source TileEntries ONCE eliminates 98% of TileAcc::Seek!
        struct ScopedSrcTilePreLock {
            Void1Fn         fn_unlock = nullptr;
            bool            active    = false;
            int32_t         tx_min    = 0;
            int32_t         ty_min    = 0;
            int32_t         grid_w    = 0;
            int32_t         grid_h    = 0;
            int32_t         grid_n    = 0;
            void*           te[16]{};
            const uint32_t* rgb[16]{};
            const uint8_t*  a[16]{};
            ~ScopedSrcTilePreLock() noexcept {
                if (active && fn_unlock) {
                    for (int32_t k = 0; k < grid_n; ++k) {
                        if (te[k]) fn_unlock(te[k]);
                    }
                }
            }
        } prelock;

        if (dv_x != 0 && fn_te_lock_read_ && fn_te_unlock_read_) {
            const int32_t src_fmt     = *reinterpret_cast<const int32_t*>(src_off + 0x98);
            const int32_t src_bpc     = *reinterpret_cast<const int32_t*>(src_off + 0x9C);
            const int32_t src_rgb_off = *reinterpret_cast<const int32_t*>(src_off + 0xA8);
            const int32_t src_tw      = *reinterpret_cast<const int32_t*>(src_off + 0xC0);
            const int32_t src_th      = *reinterpret_cast<const int32_t*>(src_off + 0xC4);
            const int32_t src_def     = *reinterpret_cast<const int32_t*>(src_off + 0xD8);
            const int32_t cur_ovr     = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(src_lock) + 0x38 + 0x84);
            const uint8_t* te_beg     = *reinterpret_cast<const uint8_t* const*>(src_off + 0x100);
            const uint8_t* te_end     = *reinterpret_cast<const uint8_t* const*>(src_off + 0x108);
            if (src_fmt == 0x21 && src_bpc == 1 && src_rgb_off == 65536 &&
                src_tw == 256 && src_th == 256 && src_def == 0 && cur_ovr == 0 &&
                te_beg && te_end > te_beg) {
                int32_t min_sx = cx[0], max_sx = cx[0], min_sy = cy[0], max_sy = cy[0];
                for (int c = 1; c < 4; ++c) {
                    if (cx[c] < min_sx) min_sx = cx[c];
                    if (cx[c] > max_sx) max_sx = cx[c];
                    if (cy[c] < min_sy) min_sy = cy[c];
                    if (cy[c] > max_sy) max_sy = cy[c];
                }
                if (min_sx < 0) min_sx = 0;
                if (min_sy < 0) min_sy = 0;
                if (max_sx >= src_w) max_sx = src_w - 1;
                if (max_sy >= src_h) max_sy = src_h - 1;
                if (min_sx <= max_sx && min_sy <= max_sy) {
                    const int32_t tx0 = min_sx >> 8;
                    const int32_t tx1 = max_sx >> 8;
                    const int32_t ty0 = min_sy >> 8;
                    const int32_t ty1 = max_sy >> 8;
                    const int32_t gw  = tx1 - tx0 + 1;
                    const int32_t gh  = ty1 - ty0 + 1;
                    const int32_t gn  = gw * gh;
                    const ptrdiff_t n_tiles = (te_end - te_beg) / 0x48;
                    if (gw > 0 && gh > 0 && gn <= 16) {
                        prelock.fn_unlock = fn_te_unlock_read_;
                        prelock.active    = true;
                        prelock.tx_min    = tx0;
                        prelock.ty_min    = ty0;
                        prelock.grid_w    = gw;
                        prelock.grid_h    = gh;
                        prelock.grid_n    = gn;
                        for (int32_t ty = ty0; ty <= ty1; ++ty) {
                            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                                const int32_t tidx = ty * src_tiles_x + tx;
                                const int32_t slot = (ty - ty0) * gw + (tx - tx0);
                                if (tidx >= 0 && tidx < n_tiles) {
                                    uint8_t* te_ptr = const_cast<uint8_t*>(te_beg + static_cast<size_t>(tidx) * 0x48u);
                                    if (*reinterpret_cast<const uint64_t*>(te_ptr + 0x38u) != 0ULL) {
                                        uint8_t* data = fn_te_lock_read_(te_ptr);
                                        if (data) {
                                            prelock.te[slot]  = te_ptr;
                                            prelock.a[slot]   = data;
                                            prelock.rgb[slot] = reinterpret_cast<const uint32_t*>(data + 65536u);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        auto ensure_tile = [&](int32_t sx, int32_t sy) noexcept {
            const int32_t tx   = sx >> 8;
            const int32_t ty   = sy >> 8;
            const int32_t tidx = ty * src_tiles_x + tx;
            if (tidx != cached_tile_idx) {
                if (prelock.active &&
                    static_cast<uint32_t>(tx - prelock.tx_min) < static_cast<uint32_t>(prelock.grid_w) &&
                    static_cast<uint32_t>(ty - prelock.ty_min) < static_cast<uint32_t>(prelock.grid_h)) {
                    const int32_t slot = (ty - prelock.ty_min) * prelock.grid_w + (tx - prelock.tx_min);
                    cached_rgb      = prelock.rgb[slot];
                    cached_a        = prelock.a[slot];
                    cached_tile_idx = tidx;
                    return;
                }
                fn_lock_seek_(src_lock, sx & ~255, sy & ~255);
                cached_rgb      = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
                cached_a        = fn_alpha_ptr_(src_lock);
                cached_tile_idx = tidx;
            }
        };

        auto render_span = [&](uint32_t* dr, uint8_t* da, int32_t span_w, int32_t dst_x_abs, int32_t dst_y_abs,
                               int64_t u, int64_t v) noexcept {
            int32_t x = 0;
            if (all_in_bounds) {
                while (x < span_w) {
                    const int32_t sx = csp_fp16_to_int(u);
                    const int32_t sy = csp_fp16_to_int(v);
                    const int32_t tx0 = sx & ~255;
                    const int32_t ty0 = sy & ~255;
                    const int32_t tx1 = (tx0 + 255 < src_w - 1) ? (tx0 + 255) : (src_w - 1);
                    const int32_t ty1 = (ty0 + 255 < src_h - 1) ? (ty0 + 255) : (src_h - 1);

                    int32_t run = span_w - x;
                    run = max_steps_in_range(u, du_x, tx0, tx1, run);
                    run = max_steps_in_range(v, dv_x, ty0, ty1, run);
                    if (run < 1) run = 1;

                    ensure_tile(sx, sy);
                    nearest_tile_run_avx2(dr + x, da + x, cached_rgb, cached_a, u, v, du_x, dv_x, run, zero_skipped);

                    x += run;
                    u += static_cast<int64_t>(run) * du_x;
                    v += static_cast<int64_t>(run) * dv_x;
                }
            } else {
                while (x < span_w) {
                    int32_t sx = csp_fp16_to_int(u);
                    int32_t sy = csp_fp16_to_int(v);
                    if (sx >= 0 && sx < src_w && sy >= 0 && sy < src_h) {
                        const int32_t tx0 = sx & ~255;
                        const int32_t ty0 = sy & ~255;
                        const int32_t tx1 = (tx0 + 255 < src_w - 1) ? (tx0 + 255) : (src_w - 1);
                        const int32_t ty1 = (ty0 + 255 < src_h - 1) ? (ty0 + 255) : (src_h - 1);

                        int32_t run = span_w - x;
                        run = max_steps_in_range(u, du_x, tx0, tx1, run);
                        run = max_steps_in_range(v, dv_x, ty0, ty1, run);
                        if (run < 1) run = 1;

                        ensure_tile(sx, sy);
                        nearest_tile_run_avx2(dr + x, da + x, cached_rgb, cached_a, u, v, du_x, dv_x, run, zero_skipped);

                        x += run;
                        u += static_cast<int64_t>(run) * du_x;
                        v += static_cast<int64_t>(run) * dv_x;
                    } else if (clamp_mode == 1) {
                        if (sx < 0) sx = 0;
                        else if (sx >= src_w) sx = src_w - 1;
                        if (sy < 0) sy = 0;
                        else if (sy >= src_h) sy = src_h - 1;
                        ensure_tile(sx, sy);
                        if (cached_a && cached_rgb) {
                            const uint32_t idx = ((static_cast<uint32_t>(sy) & 0xFFu) << 8)
                                               |  (static_cast<uint32_t>(sx) & 0xFFu);
                            dr[x] = cached_rgb[idx];
                            da[x] = cached_a[idx];
                        } else {
                            if (zero_skipped) dr[x] = 0;
                            da[x] = 0;
                        }
                        ++x;
                        u += du_x;
                        v += dv_x;
                    } else {
                        int32_t oob_run = 1;
                        const int32_t rem = span_w - x;
                        if (rem > 1) {
                            int32_t best = 1;
                            if (sx < 0) {
                                const int32_t k = max_steps_in_range(u, du_x, INT32_MIN / 2, -1, rem);
                                if (k > best) best = k;
                            } else if (sx >= src_w) {
                                const int32_t k = max_steps_in_range(u, du_x, src_w, INT32_MAX / 2, rem);
                                if (k > best) best = k;
                            }
                            if (sy < 0) {
                                const int32_t k = max_steps_in_range(v, dv_x, INT32_MIN / 2, -1, rem);
                                if (k > best) best = k;
                            } else if (sy >= src_h) {
                                const int32_t k = max_steps_in_range(v, dv_x, src_h, INT32_MAX / 2, rem);
                                if (k > best) best = k;
                            }
                            oob_run = best;
                        }
                        fill_bg_span_avx2(dr + x, da + x, oob_run, bg_px, zero_skipped);
                        x += oob_run;
                        u += static_cast<int64_t>(oob_run) * du_x;
                        v += static_cast<int64_t>(oob_run) * dv_x;
                    }
                }
            }
            if (has_checker) {
                apply_checkerboard_row_avx2(dr, da, span_w, dst_x_abs, dst_y_abs, checker_shift, checker_c0, checker_c1);
            }
        };

        int64_t row_u = u0;
        int64_t row_v = v0;
        for (int32_t y = 0; y < h; ++y) {
            auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
            auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;
            render_span(dr, da, w, x0, y0 + y, row_u, row_v);
            row_u += du_y;
            row_v += dv_y;
        }

        if (track) {
            thread_local uint32_t tl_vn_calls = 0;
            thread_local uint64_t tl_vn_px    = 0;
            ++tl_vn_calls;
            tl_vn_px += static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
            if (tl_vn_calls >= 64u) {
                stats.viewport_nearest_calls.fetch_add(tl_vn_calls, std::memory_order_relaxed);
                stats.viewport_nearest_pixels.fetch_add(tl_vn_px, std::memory_order_relaxed);
                tl_vn_calls = 0;
                tl_vn_px    = 0;
            }
        }
        return true;
    }

private:
    using LockSeekFn = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using Ptr1Fn     = uint8_t*(__fastcall*)(void*);
    using Void1Fn    = void(__fastcall*)(void*);
    using Int1Fn     = int32_t(__fastcall*)(void*);

    LockSeekFn fn_lock_seek_      = nullptr;
    Ptr1Fn     fn_rgb_ptr_        = nullptr;
    Ptr1Fn     fn_alpha_ptr_      = nullptr;
    Int1Fn     fn_rgb_stride_     = nullptr;
    Int1Fn     fn_alpha_stride_   = nullptr;
    Int1Fn     fn_rgb_bpp_        = nullptr;
    Int1Fn     fn_alpha_bpp_      = nullptr;
    Ptr1Fn     fn_lock_get_off_   = nullptr;
    Int1Fn     fn_lock_tile_idx_  = nullptr;
    Int1Fn     fn_off_w_          = nullptr;
    Int1Fn     fn_off_h_          = nullptr;
    Int1Fn     fn_off_tiles_x_    = nullptr;
    Ptr1Fn     fn_te_lock_read_   = nullptr;
    Void1Fn    fn_te_unlock_read_ = nullptr;
};

// ============================================================================
// ENGINE 49v2 (v3.7.47): Zero-Skip / Partial-Row AVX2 TileSlabBlock::LockSlot (0x1434EBCD0)
// ============================================================================
inline void* tile_slab_lock_slot_nt_zero(
    uint8_t*    slab,
    uint8_t**   slot_ref,
    int32_t     read_only,
    TurboStats* stats,
    bool        track
) noexcept {
    uint8_t* slot = *slot_ref;
    const uint32_t idx0 = static_cast<uint32_t>(slot[0x18]);
    uint8_t* const weak_arr = *reinterpret_cast<uint8_t* const*>(slab + 0x58);
    uint8_t* const weak_ctrl = *reinterpret_cast<uint8_t* const*>(weak_arr + static_cast<size_t>(idx0) * 16u + 8u);

    // Exact match to 0x143458972..0x1434589C6 (atomic weak->strong probe + immediate release)
    if (weak_ctrl != nullptr) {
        auto* strong_ptr = reinterpret_cast<volatile long*>(weak_ctrl + 8);
        long cur = *strong_ptr;
        while (cur != 0) {
            const long prev = _InterlockedCompareExchange(strong_ptr, cur + 1, cur);
            if (prev == cur) {
                if (_InterlockedExchangeAdd(strong_ptr, -1) == 1) {
                    using VFn = void(__fastcall*)(void*);
                    auto** vt = *reinterpret_cast<void***>(weak_ctrl);
                    reinterpret_cast<VFn>(vt[1])(weak_ctrl); // +0x08 dispose
                    if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(weak_ctrl + 12), -1) == 1) {
                        vt = *reinterpret_cast<void***>(weak_ctrl);
                        reinterpret_cast<VFn>(vt[2])(weak_ctrl); // +0x10 destroy
                    }
                }
                break;
            }
            cur = prev;
        }
    }

    uint8_t* const slab_data = *reinterpret_cast<uint8_t* const*>(slab + 0x38);
    if (!slab_data) return nullptr;

    ++(*reinterpret_cast<int32_t*>(slab + 0x94));
    if (read_only == 0) {
        *reinterpret_cast<uint32_t*>(*slot_ref + 0x1C) |= 1u;
    }

    slot = *slot_ref;
    const int64_t  block_size = static_cast<int64_t>(*reinterpret_cast<const int32_t*>(slab + 0x18));
    const uint32_t idx        = static_cast<uint32_t>(slot[0x18]);
    const int32_t  byte_off32 = static_cast<int32_t>(idx * static_cast<uint32_t>(block_size));
    uint8_t* const ptr        = slab_data + static_cast<int64_t>(byte_off32);

    if ((*reinterpret_cast<const uint32_t*>(slot + 0x1C) & 2u) == 0u) {
        if (block_size > 0) {
            const uint32_t blk32 = static_cast<uint32_t>(block_size);
            if (tl_slab_zero_mode == 1 && blk32 == tl_slab_zero_expected_blk) {
                // Full-tile overwrite caller: skip redundant 64KB / 320KB zero completely!
                tl_slab_zero_was_skipped = true;
                tl_slab_zero_skipped_ptr = ptr;
                tl_slab_zero_skipped_blk = blk32;
                g_diag_slab_skip_calls.fetch_add(1, std::memory_order_relaxed);
                g_diag_slab_saved_bytes.fetch_add(blk32, std::memory_order_relaxed);
            } else if (tl_slab_zero_mode == 2 &&
                       (tl_slab_zero_expected_blk == 0u || blk32 == tl_slab_zero_expected_blk) &&
                       tl_slab_zero_valid_rows > 0 && tl_slab_zero_valid_rows < 256u) {
                // Partial-height strip tile (e.g., 24px Timeline row / ruler): zero ONLY valid rows!
                const size_t vr = static_cast<size_t>(tl_slab_zero_valid_rows);
                if (blk32 == 327680u) {
                    zero_memory_avx2(ptr, vr * 256u);           // Alpha rows [0..vr)
                    zero_memory_avx2(ptr + 65536u, vr * 1024u); // RGBX  rows [0..vr)
                    const size_t zeroed = vr * 1280u;
                    g_diag_slab_zero_calls.fetch_add(1, std::memory_order_relaxed);
                    g_diag_slab_zero_bytes.fetch_add(zeroed, std::memory_order_relaxed);
                    g_diag_slab_saved_bytes.fetch_add(327680u - zeroed, std::memory_order_relaxed);
                    g_diag_slab_skip_calls.fetch_add(1, std::memory_order_relaxed);
                } else if (blk32 == 65536u) {
                    const size_t zeroed = vr * 256u;
                    zero_memory_avx2(ptr, zeroed);
                    g_diag_slab_zero_calls.fetch_add(1, std::memory_order_relaxed);
                    g_diag_slab_zero_bytes.fetch_add(zeroed, std::memory_order_relaxed);
                    g_diag_slab_saved_bytes.fetch_add(65536u - zeroed, std::memory_order_relaxed);
                    g_diag_slab_skip_calls.fetch_add(1, std::memory_order_relaxed);
                } else {
                    zero_memory_avx2(ptr, static_cast<size_t>(block_size));
                    g_diag_slab_zero_calls.fetch_add(1, std::memory_order_relaxed);
                    g_diag_slab_zero_bytes.fetch_add(blk32, std::memory_order_relaxed);
                }
            } else {
                zero_memory_avx2(ptr, static_cast<size_t>(block_size));
                g_diag_slab_zero_calls.fetch_add(1, std::memory_order_relaxed);
                g_diag_slab_zero_bytes.fetch_add(blk32, std::memory_order_relaxed);
                g_diag_slab_last_blk.store(blk32, std::memory_order_relaxed);
            }
        }
        *reinterpret_cast<uint32_t*>(*slot_ref + 0x1C) |= 2u;
        if (track && stats) {
            thread_local uint32_t tl_nt_zeros = 0;
            if (++tl_nt_zeros >= 64u) {
                stats->tile_slab_nt_zeros.fetch_add(tl_nt_zeros, std::memory_order_relaxed);
                tl_nt_zeros = 0;
            }
        }
    }
    return ptr;
}

} // namespace csp_turbo
