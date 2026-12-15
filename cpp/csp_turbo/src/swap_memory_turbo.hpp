#pragma once
// ============================================================================
// CSP-Turbo Swap & Memory-Pressure Engine (v3.7.46)
//
// Two cooperating subsystems verified against CLIPStudioPaint.exe 5.2.1.0:
//
// 1. CspMemPressureMonitor (Closed-Loop MemCheck Budget Controller):
//    Disassembly of CSP's TileSlabManager::MemCheck (0x14349D730 -> 0x142193D20)
//    proved that CSP decides whether to evict active canvas tiles to SWP_0 by
//    comparing GetProcessMemoryInfo().PrivateUsage against SwapManager's
//    VramLimitPercent ceiling (0.80 * VramLimitPercent% * TotalPhys).
//    When PrivateUsage exceeds that ceiling, CSP crushes SlabMgr_A down to its
//    hard 64 MB floor (52 slabs!) and thrashes SWP_0 on every rendered frame.
//    CspMemPressureMonitor samples CSP's live ceiling and PrivateUsage every
//    200 ms, guarantees a swap-free breathing reserve (up to 768 MB) for CSP's
//    own tile slabs, dynamically caps CompositeTileCache (E15) &
//    VirtualTileSlabPool (E27), and immediately drains/trims them before
//    CSP-Turbo can ever push CSP over its MemCheck threshold.
//
// 2. CoalescedSwapIoEngine (SWP_0 Contiguous-Run SwapIn / SwapOut):
//    Disassembly of TileSlab::SwapIn (0x1434EBEC0) and TileSlab::SwapOut
//    (0x1434EC180) proved that CSP loops over every slot in a 1.25 MB slab
//    (up to 80 x 16 KB slots) and issues a separate SetFilePointerEx +
//    ReadFile/WriteFile syscall per slot while holding the global swap mutex
//    (0x1434A41E0 / 0x1434A4720). CoalescedSwapIoEngine merges contiguous
//    active/dirty slot indices into minimal runs (typically 1 single I/O per
//    1.25 MB slab = up to 80x fewer syscalls under the global swap lock) with
//    zero heap allocations and 100% bit-exact slot flags and refcounting.
// ============================================================================

#include "ui_turbo_engines.hpp"
#include "gpu_vram_exempt.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <intrin.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>

namespace csp_turbo {

// ============================================================================
// PART 1: Pure Unit-Testable Memory-Pressure Budget Controller
// ============================================================================
struct MemPressureBudgets {
    uint64_t mem_limit_bytes       = 0;
    uint64_t priv_usage_bytes      = 0;
    uint64_t csp_slab_bytes        = 0;
    uint64_t headroom_bytes        = 0;
    uint64_t avail_for_turbo_bytes = 0;
    uint64_t eff_comp_cache_bytes  = 0;
    uint64_t eff_slab_pool_bytes   = 0;
    bool     under_pressure        = false;
    bool     pause_slab_pool       = false;
    bool     pause_comp_cache      = false;
    // Dedicated-VRAM exemption (appended; internal): priv_usage_bytes above is the exempted value CSP's MemCheck
    // sees; raw_priv_usage_bytes is GetProcessMemoryInfo().PrivateUsage as measured.
    uint64_t raw_priv_usage_bytes  = 0;
    uint64_t vram_exempt_bytes     = 0;
};

inline MemPressureBudgets compute_memory_budgets(
    uint64_t mem_limit_bytes,
    uint64_t priv_usage_bytes,
    uint64_t cur_comp_bytes,
    uint64_t cur_slab_bytes,
    uint32_t cfg_comp_mb,
    uint32_t cfg_slab_mb,
    uint64_t csp_slab_bytes = 0ULL
) noexcept {
    MemPressureBudgets out{};
    out.mem_limit_bytes  = mem_limit_bytes;
    out.priv_usage_bytes = priv_usage_bytes;
    out.csp_slab_bytes   = csp_slab_bytes;

    const uint64_t cfg_comp_bytes = static_cast<uint64_t>(cfg_comp_mb) * 1024ULL * 1024ULL;
    const uint64_t cfg_slab_bytes = static_cast<uint64_t>(cfg_slab_mb) * 1024ULL * 1024ULL;

    // Fallback if mem_limit could not be resolved: honor user config without throttling.
    if (mem_limit_bytes < 512ULL * 1024ULL * 1024ULL) {
        out.eff_comp_cache_bytes = cfg_comp_bytes;
        out.eff_slab_pool_bytes  = cfg_slab_bytes;
        return out;
    }

    // Reserve min(768 MB, mem_limit / 6) strictly for CSP's own TileSlabManager
    // so CSP-Turbo caches never push PrivateUsage across MemCheck.
    constexpr uint64_t kMaxReserve = 768ULL * 1024ULL * 1024ULL;
    const uint64_t sixth   = mem_limit_bytes / 6ULL;
    const uint64_t reserve = (sixth < kMaxReserve) ? sixth : kMaxReserve;

    const uint64_t turbo_held     = cur_comp_bytes + cur_slab_bytes;
    const uint64_t non_turbo_priv = (priv_usage_bytes > turbo_held)
        ? (priv_usage_bytes - turbo_held) : 0ULL;

    out.headroom_bytes = (mem_limit_bytes > priv_usage_bytes)
        ? (mem_limit_bytes - priv_usage_bytes) : 0ULL;
    out.avail_for_turbo_bytes = (mem_limit_bytes > non_turbo_priv + reserve)
        ? (mem_limit_bytes - non_turbo_priv - reserve) : 0ULL;

    constexpr uint64_t kMinTurboAvail      = 128ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMinSlabBytes       =  32ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMinCompBytes       =  64ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kHardHeadroom       = 256ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kHealthyCspSlabMin  =  384ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kRichCspSlabMin     =  512ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kTightCompFloor     =  128ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kModestCompCap      =  256ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kRichCompCap        = 1280ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kOverLimitGrace     =  512ULL * 1024ULL * 1024ULL;

    // VirtualTileSlabPool (E27) hoards freed OS slabs -> strictly gated on free headroom below mem_limit.
    uint64_t slab_cap = 0ULL;
    if (out.avail_for_turbo_bytes >= kMinTurboAvail) {
        slab_cap = out.avail_for_turbo_bytes / 4ULL;
        if (slab_cap > cfg_slab_bytes) slab_cap = cfg_slab_bytes;
        if (slab_cap < kMinSlabBytes)  slab_cap = 0ULL;
    }

    // Slab-aware transient recycling floor: when CSP holds rich live slabs (>= 512 MB) and still
    // keeps >= kHardHeadroom (256 MB) free below mem_limit, retain a compact 32-64 MB slab pool
    // strictly inside the margin above kHardHeadroom so transient WM_PAINT tile buffers recycle in
    // userspace instead of hammering OS VirtualAlloc/VirtualFree (~6% of WM_PAINT samples).
    // Uses (headroom + cur_slab - kHardHeadroom) so filling the 64 MB pool never self-oscillates,
    // and drains immediately to 0 MB whenever headroom drops below kHardHeadroom or over_limit!
    const bool over_limit_pre = (priv_usage_bytes > mem_limit_bytes);
    if (slab_cap < kMinSlabBytes && !over_limit_pre && csp_slab_bytes >= kRichCspSlabMin &&
        cfg_slab_bytes >= kMinSlabBytes &&
        (out.headroom_bytes + cur_slab_bytes) >= (kHardHeadroom + kMinSlabBytes)) {
        constexpr uint64_t kTransientSlabCap = 64ULL * 1024ULL * 1024ULL;
        const uint64_t safe_above_hard = (out.headroom_bytes + cur_slab_bytes) - kHardHeadroom;
        uint64_t floor_slab = (safe_above_hard < kTransientSlabCap) ? safe_above_hard : kTransientSlabCap;
        if (floor_slab > cfg_slab_bytes) floor_slab = cfg_slab_bytes;
        if (floor_slab >= kMinSlabBytes) {
            slab_cap = floor_slab;
        }
    }

    // CompositeTileCache (E15) stores LZ4-compressed composite tiles (~4-10x denser than raw CSP slabs).
    // On large animations CSP's SlabMgr intentionally fills RAM up to mem_limit, so headroom is naturally
    // small even when SlabMgr holds gigabytes of active slabs. Only pause CompositeTileCache when SlabMgr
    // itself is genuinely starved (< 384 MB) or PrivateUsage is > 512 MB over mem_limit!
    uint64_t comp_cap = 0ULL;
    if (out.avail_for_turbo_bytes >= kMinTurboAvail) {
        comp_cap = out.avail_for_turbo_bytes / 2ULL;
        if (comp_cap > cfg_comp_bytes) comp_cap = cfg_comp_bytes;
        if (comp_cap < kMinCompBytes)  comp_cap = 0ULL;
    }

    const bool csp_slabs_healthy = (csp_slab_bytes >= kHealthyCspSlabMin);
    const bool over_limit        = (priv_usage_bytes > mem_limit_bytes);
    const bool over_grace        = (priv_usage_bytes > mem_limit_bytes + kOverLimitGrace);
    bool slab_aware_comp_ok = false;
    if (csp_slabs_healthy && cfg_comp_bytes >= kMinCompBytes) {
        const uint64_t pool_held     = turbo_held + csp_slab_bytes;
        const uint64_t non_pool_priv = (priv_usage_bytes > pool_held)
            ? (priv_usage_bytes - pool_held) : 0ULL;
        const uint64_t poolable      = (mem_limit_bytes > non_pool_priv)
            ? (mem_limit_bytes - non_pool_priv) : 0ULL;
        uint64_t fair_comp = 0ULL;
        if (over_grace) {
            // > 512 MB over CSP's MemCheck ceiling: shed CompositeTileCache completely so CSP stops swapping!
            fair_comp = 0ULL;
        } else if (over_limit) {
            // CSP's TileSlabManager::MemCheck starts swapping to SWP_0 the moment PrivateUsage > mem_limit!
            // Shed the exact overshoot + 128 MB breathing buffer immediately so PrivateUsage drops below
            // mem_limit without forcing disk SwapOut/SwapIn stalls after zoom allocates new mipmap slabs.
            constexpr uint64_t kOverLimitShedBuffer = 128ULL * 1024ULL * 1024ULL;
            const uint64_t excess = (priv_usage_bytes - mem_limit_bytes) + kOverLimitShedBuffer;
            const uint64_t shed_target = (cur_comp_bytes > excess) ? (cur_comp_bytes - excess) : 0ULL;
            fair_comp = (shed_target < kModestCompCap) ? shed_target : kModestCompCap;
            if (fair_comp < kMinCompBytes) fair_comp = 0ULL;
        } else if (csp_slab_bytes >= kRichCspSlabMin) {
            // Plenty of live CSP slabs (e.g. 1.3-7.5 GB) and still <= mem_limit: give CompositeTileCache
            // up to 1/3 of poolable RAM (capped at 1.25 GB), STRICTLY bounded so CompositeTileCache
            // leaves a 128 MB anti-swap cushion below mem_limit (never driving PrivateUsage across
            // CSP's MemCheck ceiling and flapping pause=0/1 during saves or playback — Issue #92).
            constexpr uint64_t kNearLimitCushion = 128ULL * 1024ULL * 1024ULL;
            const uint64_t total_comp_room = cur_comp_bytes + out.headroom_bytes;
            const uint64_t safe_ceiling = (total_comp_room > kNearLimitCushion)
                ? (total_comp_room - kNearLimitCushion) : 0ULL;
            fair_comp = poolable / 3ULL;
            if (fair_comp < kTightCompFloor) fair_comp = kTightCompFloor;
            if (fair_comp > kRichCompCap)    fair_comp = kRichCompCap;
            if (fair_comp > safe_ceiling)    fair_comp = safe_ceiling;
            if (fair_comp < kMinCompBytes)   fair_comp = 0ULL;
        } else {
            constexpr uint64_t kNearLimitCushion = 128ULL * 1024ULL * 1024ULL;
            const uint64_t total_comp_room = cur_comp_bytes + out.headroom_bytes;
            const uint64_t safe_ceiling = (total_comp_room > kNearLimitCushion)
                ? (total_comp_room - kNearLimitCushion) : 0ULL;
            fair_comp = poolable / 6ULL;
            if (fair_comp > kModestCompCap)  fair_comp = kModestCompCap;
            if (fair_comp > safe_ceiling)    fair_comp = safe_ceiling;
            if (fair_comp < kMinCompBytes)   fair_comp = 0ULL;
        }
        if (fair_comp > cfg_comp_bytes) fair_comp = cfg_comp_bytes;
        if (fair_comp >= kMinCompBytes) {
            if (fair_comp > comp_cap) comp_cap = fair_comp;
            slab_aware_comp_ok = true;
        }
    }

    out.eff_slab_pool_bytes  = slab_cap;
    out.eff_comp_cache_bytes = comp_cap;
    out.under_pressure       = (out.headroom_bytes < reserve) || (out.avail_for_turbo_bytes < kMinTurboAvail);
    out.pause_slab_pool      = (slab_cap == 0ULL) || (out.headroom_bytes < kHardHeadroom);
    out.pause_comp_cache     = (comp_cap == 0ULL) || (!slab_aware_comp_ok && out.headroom_bytes < kHardHeadroom);
    return out;
}

// Compute safe target byte cap for Render3DTileCache (E51v2).
// Always preserves a compact 32 MB floor even under memory pressure so static 3D layers
// (~10-32 MB cache) are never wiped to 0 MB every 200 ms and forced into 100+ ms OpenGL re-renders!
inline size_t compute_render3d_cache_target_bytes(const MemPressureBudgets& b) noexcept {
    constexpr uint64_t kFloor3D =  32ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kCap3D   = 128ULL * 1024ULL * 1024ULL;
    if (b.pause_comp_cache) return static_cast<size_t>(kFloor3D);
    uint64_t q = b.eff_comp_cache_bytes / 4ULL;
    if (q < kFloor3D) q = kFloor3D;
    if (q > kCap3D)   q = kCap3D;
    return static_cast<size_t>(q);
}

class CspMemPressureMonitor {
public:
    // Verified CSP 5.2.1.0 RVAs:
    //   0x14603D9F0 (RVA 0x603D9F0): global shared_ptr<SwapManager>* (read @ 0x14349F654)
    //   SwapManager+0x18 -> Coordinator* (+0x78 = mem_limit_bytes)
    //   SwapManager+0x28 -> SlabMgr_A*   (+0x58 = mem_limit_bytes)
    static constexpr uint64_t kRvaSwapMgrSingleton = 0x603D9F0ULL;
    static constexpr uint64_t kRefreshIntervalMs   = 200ULL;

    void init(uint8_t* exe_base, uint64_t swap_mgr_global_rva) noexcept {
        exe_base_           = exe_base;
        swap_mgr_global_rva_= swap_mgr_global_rva;
        last_refresh_ms_.store(0ULL, std::memory_order_relaxed);
    }

    // Fast lock-free hot-path queries (single atomic load, <1 ns)
    bool pause_slab_pool() const noexcept {
        return pause_slab_pool_.load(std::memory_order_relaxed);
    }
    bool pause_comp_cache() const noexcept {
        return pause_comp_cache_.load(std::memory_order_relaxed);
    }
    bool under_pressure() const noexcept {
        return under_pressure_.load(std::memory_order_relaxed);
    }
    uint64_t last_mem_limit() const noexcept {
        return last_mem_limit_.load(std::memory_order_relaxed);
    }
    uint64_t last_priv_usage() const noexcept {
        return last_priv_usage_.load(std::memory_order_relaxed);
    }
    uint64_t last_csp_slab_bytes() const noexcept {
        return last_csp_slab_bytes_.load(std::memory_order_relaxed);
    }
    uint64_t last_eff_comp_bytes() const noexcept {
        return last_eff_comp_bytes_.load(std::memory_order_relaxed);
    }
    uint64_t last_eff_slab_bytes() const noexcept {
        return last_eff_slab_bytes_.load(std::memory_order_relaxed);
    }
    uint64_t slab_drains() const noexcept {
        return slab_drains_.load(std::memory_order_relaxed);
    }
    uint64_t comp_trims() const noexcept {
        return comp_trims_.load(std::memory_order_relaxed);
    }

    void note_slab_drain() noexcept {
        slab_drains_.fetch_add(1ULL, std::memory_order_relaxed);
    }
    void note_comp_trim() noexcept {
        comp_trims_.fetch_add(1ULL, std::memory_order_relaxed);
    }

    // Refreshes at most once every kRefreshIntervalMs (or immediately if force == true).
    // Returns true if this call actually performed a refresh and wrote out_budgets.
    bool maybe_refresh(
        uint64_t            cur_comp_bytes,
        uint64_t            cur_slab_bytes,
        uint32_t            cfg_comp_mb,
        uint32_t            cfg_slab_mb,
        MemPressureBudgets& out_budgets,
        bool                force = false
    ) noexcept {
        const uint64_t now_ms = GetTickCount64();
        const uint64_t prev   = last_refresh_ms_.load(std::memory_order_relaxed);
        if (!force && prev != 0ULL && (now_ms - prev) < kRefreshIntervalMs) {
            return false;
        }
        if (refreshing_.exchange(true, std::memory_order_acquire)) {
            return false;
        }

        uint64_t csp_slab_bytes = 0ULL;
        const uint64_t mem_limit  = read_csp_mem_state(csp_slab_bytes);
        const uint64_t priv_raw   = read_process_private_usage();
        // Dedicated RTX VRAM charged to PrivateUsage by WDDM is not CSP RAM: subtract the same physical-RAM-guarded
        // exemption the QuerySystemAndProcessMemory detour applies, so E15 / E27 / E51 never drain on VRAM.
        const uint64_t avail_phys = read_avail_phys();
        const uint64_t priv_usage = vram_exempt::apply_private_usage(
            priv_raw, vram_exempt::current_raw(), avail_phys, exempt_enabled_.load(std::memory_order_relaxed));
        out_budgets = compute_memory_budgets(
            mem_limit, priv_usage, cur_comp_bytes, cur_slab_bytes, cfg_comp_mb, cfg_slab_mb, csp_slab_bytes
        );
        out_budgets.raw_priv_usage_bytes = priv_raw;
        out_budgets.vram_exempt_bytes    = priv_raw - priv_usage;
        last_vram_exempt_.store(out_budgets.vram_exempt_bytes, std::memory_order_relaxed);

        // Require 3 consecutive starved samples (>= 600 ms) before allowing a full cache wipe to 0,
        // preventing transient 200 ms RenderPreCache allocation spikes from nuking 8,000+ cached tiles!
        if (out_budgets.pause_comp_cache) {
            const uint32_t streak = comp_starved_streak_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (streak < 3u && cur_comp_bytes > 0ULL && cfg_comp_mb >= 64u) {
                out_budgets.pause_comp_cache = false;
                const uint64_t floor_b = 128ULL * 1024ULL * 1024ULL;
                if (out_budgets.eff_comp_cache_bytes < floor_b) {
                    out_budgets.eff_comp_cache_bytes = floor_b;
                }
            }
        } else {
            comp_starved_streak_.store(0u, std::memory_order_relaxed);
        }

        last_mem_limit_.store(out_budgets.mem_limit_bytes, std::memory_order_relaxed);
        last_priv_usage_.store(out_budgets.priv_usage_bytes, std::memory_order_relaxed);
        last_csp_slab_bytes_.store(out_budgets.csp_slab_bytes, std::memory_order_relaxed);
        last_eff_comp_bytes_.store(out_budgets.eff_comp_cache_bytes, std::memory_order_relaxed);
        last_eff_slab_bytes_.store(out_budgets.eff_slab_pool_bytes, std::memory_order_relaxed);
        under_pressure_.store(out_budgets.under_pressure, std::memory_order_relaxed);
        pause_slab_pool_.store(out_budgets.pause_slab_pool, std::memory_order_relaxed);
        pause_comp_cache_.store(out_budgets.pause_comp_cache, std::memory_order_relaxed);

        last_refresh_ms_.store(now_ms, std::memory_order_release);
        refreshing_.store(false, std::memory_order_release);
        return true;
    }

    // Stock Mode / live switch off: exact passthrough (no exemption).
    void set_vram_exempt_enabled(bool on) noexcept { exempt_enabled_.store(on, std::memory_order_relaxed); }
    uint64_t last_vram_exempt() const noexcept { return last_vram_exempt_.load(std::memory_order_relaxed); }

    bool try_begin_drain() noexcept {
        return !draining_.exchange(true, std::memory_order_acquire);
    }
    void end_drain() noexcept {
        draining_.store(false, std::memory_order_release);
    }

private:
    static uint64_t read_swap_mgr_state_seh(const uint8_t* exe_base, uint64_t rva, uint64_t& out_csp_slab_bytes) noexcept {
        out_csp_slab_bytes = 0ULL;
        if (!exe_base || rva == 0ULL) return 0ULL;
        uint64_t limit = 0ULL;
        __try {
            const auto* sp_holder = *reinterpret_cast<const uint8_t* const*>(exe_base + rva);
            if (!sp_holder) return 0ULL;
            const auto* mgr = *reinterpret_cast<const uint8_t* const*>(sp_holder);
            if (!mgr) return 0ULL;
            const auto* coord = *reinterpret_cast<const uint8_t* const*>(mgr + 0x18u);
            if (coord) {
                const uint64_t lim = *reinterpret_cast<const uint64_t*>(coord + 0x78u);
                if (lim >= 512ULL * 1024ULL * 1024ULL && lim <= 2048ULL * 1024ULL * 1024ULL * 1024ULL) {
                    limit = lim;
                }
            }
            uint64_t slabs = 0ULL;
            const auto* slab_a = *reinterpret_cast<const uint8_t* const*>(mgr + 0x28u);
            if (slab_a) {
                if (limit == 0ULL) {
                    const uint64_t lim = *reinterpret_cast<const uint64_t*>(slab_a + 0x58u);
                    if (lim >= 512ULL * 1024ULL * 1024ULL && lim <= 2048ULL * 1024ULL * 1024ULL * 1024ULL) {
                        limit = lim;
                    }
                }
                const int64_t sa = *reinterpret_cast<const int64_t*>(slab_a + 0x48u);
                if (sa > 0 && sa <= 512LL * 1024LL * 1024LL * 1024LL) slabs += static_cast<uint64_t>(sa);
            }
            const auto* slab_b = *reinterpret_cast<const uint8_t* const*>(mgr + 0x38u);
            if (slab_b) {
                const int64_t sb = *reinterpret_cast<const int64_t*>(slab_b + 0x48u);
                if (sb > 0 && sb <= 512LL * 1024LL * 1024LL * 1024LL) slabs += static_cast<uint64_t>(sb);
            }
            out_csp_slab_bytes = slabs;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return limit;
        }
        return limit;
    }

    uint64_t read_csp_mem_state(uint64_t& out_csp_slab_bytes) const noexcept {
        out_csp_slab_bytes = 0ULL;
        if (swap_mgr_global_rva_ != 0ULL && exe_base_) {
            const uint64_t live = read_swap_mgr_state_seh(exe_base_, swap_mgr_global_rva_, out_csp_slab_bytes);
            if (live >= 512ULL * 1024ULL * 1024ULL) return live;
        }
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys >= 1024ULL * 1024ULL * 1024ULL) {
            // Conservative fallback (50% of physical RAM) if SwapManager not yet constructed.
            return ms.ullTotalPhys / 2ULL;
        }
        return 0ULL;
    }

    static uint64_t read_avail_phys() noexcept {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        return GlobalMemoryStatusEx(&ms) ? static_cast<uint64_t>(ms.ullAvailPhys) : 0ULL;
    }

    static uint64_t read_process_private_usage() noexcept {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            return static_cast<uint64_t>(pmc.PrivateUsage);
        }
        return 0ULL;
    }

    uint8_t*              exe_base_            = nullptr;
    uint64_t              swap_mgr_global_rva_ = 0ULL;
    std::atomic<uint64_t> last_refresh_ms_{0};
    std::atomic<bool>     refreshing_{false};
    std::atomic<bool>     draining_{false};
    std::atomic<bool>     under_pressure_{false};
    std::atomic<bool>     pause_slab_pool_{false};
    std::atomic<bool>     pause_comp_cache_{false};
    std::atomic<uint64_t> last_mem_limit_{0};
    std::atomic<uint64_t> last_priv_usage_{0};
    std::atomic<uint64_t> last_csp_slab_bytes_{0};
    std::atomic<uint64_t> last_eff_comp_bytes_{0};
    std::atomic<uint64_t> last_eff_slab_bytes_{0};
    std::atomic<uint64_t> slab_drains_{0};
    std::atomic<uint64_t> comp_trims_{0};
    std::atomic<uint32_t> comp_starved_streak_{0};
    std::atomic<bool>     exempt_enabled_{true};
    std::atomic<uint64_t> last_vram_exempt_{0};
};

// ============================================================================
// PART 2: Coalesced Contiguous-Run SWP_0 Slab I/O (SwapIn / SwapOut)
// ============================================================================
struct SwapIoRun {
    uint16_t start_slot = 0;
    uint16_t slot_count = 0;
};

// Merges set bits in a 256-bit slot bitmap into maximal contiguous [start, count) runs.
// Pure, branch-light, unit-testable helper.
inline int32_t coalesce_slot_runs(
    const uint64_t mask[4],
    int32_t        slot_cap,
    SwapIoRun*     out_runs,
    int32_t        max_runs
) noexcept {
    if (!mask || !out_runs || slot_cap <= 0 || max_runs <= 0) return 0;
    if (slot_cap > 256) slot_cap = 256;

    int32_t run_count = 0;
    int32_t run_start = -1;
    for (int32_t idx = 0; idx < slot_cap; ++idx) {
        const bool set = ((mask[idx >> 6] >> (idx & 63)) & 1ULL) != 0ULL;
        if (set) {
            if (run_start < 0) run_start = idx;
        } else if (run_start >= 0) {
            if (run_count < max_runs) {
                out_runs[run_count++] = SwapIoRun{
                    static_cast<uint16_t>(run_start),
                    static_cast<uint16_t>(idx - run_start)
                };
            }
            run_start = -1;
        }
    }
    if (run_start >= 0 && run_count < max_runs) {
        out_runs[run_count++] = SwapIoRun{
            static_cast<uint16_t>(run_start),
            static_cast<uint16_t>(slot_cap - run_start)
        };
    }
    return run_count;
}

using TileSlabSwapIoFn  = int32_t(__fastcall*)(void* slab, void* pwfile);
using SwapViewReadFn    = int32_t(__fastcall*)(void* swap_view, void* dst, int64_t rel_off, uint32_t byte_count);
using SwapViewWriteFn   = int32_t(__fastcall*)(void* swap_view, const void* src, int64_t rel_off, uint32_t byte_count);

class CoalescedSwapIoEngine {
public:
    static constexpr uint64_t kRvaSwapRead  = 0x34A4160ULL;
    static constexpr uint64_t kRvaSwapWrite = 0x34A46A0ULL;

    void init(uint8_t* exe_base, SwapViewReadFn fn_read = nullptr, SwapViewWriteFn fn_write = nullptr) noexcept {
        fn_swap_read_  = fn_read  ? fn_read  : (exe_base ? reinterpret_cast<SwapViewReadFn>(exe_base + kRvaSwapRead)   : nullptr);
        fn_swap_write_ = fn_write ? fn_write : (exe_base ? reinterpret_cast<SwapViewWriteFn>(exe_base + kRvaSwapWrite) : nullptr);
    }

    int32_t swap_in(TileSlabSwapIoFn orig, void* slab, void* pwfile, bool enabled) noexcept {
        if (!enabled || !fn_swap_read_ || !slab || !pwfile) {
            return orig(slab, pwfile);
        }
        int32_t res = 1;
        if (try_coalesced_io_seh(slab, pwfile, true, res)) {
            return res;
        }
        fallbacks_.fetch_add(1ULL, std::memory_order_relaxed);
        return orig(slab, pwfile);
    }

    int32_t swap_out(TileSlabSwapIoFn orig, void* slab, void* pwfile, bool enabled) noexcept {
        if (!enabled || !fn_swap_write_ || !slab || !pwfile) {
            return orig(slab, pwfile);
        }
        int32_t res = 1;
        if (try_coalesced_io_seh(slab, pwfile, false, res)) {
            return res;
        }
        fallbacks_.fetch_add(1ULL, std::memory_order_relaxed);
        return orig(slab, pwfile);
    }

    uint64_t in_slabs()          const noexcept { return in_slabs_.load(std::memory_order_relaxed); }
    uint64_t in_orig_ios()       const noexcept { return in_orig_ios_.load(std::memory_order_relaxed); }
    uint64_t in_coalesced_ios()  const noexcept { return in_coalesced_ios_.load(std::memory_order_relaxed); }
    uint64_t out_slabs()         const noexcept { return out_slabs_.load(std::memory_order_relaxed); }
    uint64_t out_orig_ios()      const noexcept { return out_orig_ios_.load(std::memory_order_relaxed); }
    uint64_t out_coalesced_ios() const noexcept { return out_coalesced_ios_.load(std::memory_order_relaxed); }
    uint64_t fallbacks()         const noexcept { return fallbacks_.load(std::memory_order_relaxed); }

private:
    // Exact stack-allocated mirror of 0x1434A2960 (SwapView) so SwapRead/SwapWrite perform
    // ZERO heap new/delete per slab!
    struct SwapViewInner {
        void*    pwfile      = nullptr; // +0x00
        int64_t  base_offset = 0;       // +0x08
        uint32_t slab_bytes  = 0;       // +0x10
        uint32_t pad_        = 0;
    };
    struct SwapView {
        void*          pwfile = nullptr; // +0x00
        SwapViewInner* inner  = nullptr; // +0x08
    };

    static bool try_lock_weak(const BoostSharedPtr& wk, BoostSharedPtr& out) noexcept {
        out.ptr  = nullptr;
        out.ctrl = nullptr;
        uint8_t* ctrl = wk.ctrl;
        if (!ctrl) return false;
        auto* use_cnt = reinterpret_cast<volatile long*>(ctrl + 8);
        long cur = *use_cnt;
        while (cur != 0) {
            const long prev = _InterlockedCompareExchange(use_cnt, cur + 1, cur);
            if (prev == cur) {
                out.ptr  = wk.ptr;
                out.ctrl = ctrl;
                return (out.ptr != nullptr);
            }
            cur = prev;
        }
        return false;
    }

    bool try_coalesced_io_impl(void* slab_v, void* pwfile, bool is_read, int32_t& out_res) noexcept {
        auto* slab = reinterpret_cast<uint8_t*>(slab_v);
        const int32_t slot_bytes = *reinterpret_cast<const int32_t*>(slab + 0x18u);
        const int32_t slot_cap   = *reinterpret_cast<const int32_t*>(slab + 0x1Cu);
        if (slot_bytes <= 0 || slot_cap <= 0 || slot_cap > 256) return false;
        const int64_t total64 = static_cast<int64_t>(slot_bytes) * static_cast<int64_t>(slot_cap);
        if (total64 <= 0 || total64 > 64LL * 1024LL * 1024LL) return false;
        const uint32_t total_bytes = static_cast<uint32_t>(total64);

        auto* slab_buf = *reinterpret_cast<uint8_t* const*>(slab + 0x38u);
        const int32_t buf_sz = *reinterpret_cast<const int32_t*>(slab + 0x40u);
        if (!slab_buf || buf_sz < static_cast<int32_t>(total_bytes)) return false;

        const int64_t file_base = *reinterpret_cast<const int64_t*>(slab + 0x28u);
        const auto* vec_beg = *reinterpret_cast<const BoostSharedPtr* const*>(slab + 0x58u);
        const auto* vec_end = *reinterpret_cast<const BoostSharedPtr* const*>(slab + 0x60u);
        if (!vec_beg || !vec_end || vec_end < vec_beg) return false;
        const ptrdiff_t count_pd = vec_end - vec_beg;
        if (count_pd < 0 || count_pd > 256) return false;
        const int32_t vec_count = static_cast<int32_t>(count_pd);

        if (vec_count == 0) {
            out_res = 1;
            if (is_read) in_slabs_.fetch_add(1ULL, std::memory_order_relaxed);
            else         out_slabs_.fetch_add(1ULL, std::memory_order_relaxed);
            return true;
        }

        // Pass 1: Lock all live weak_ptrs once and build a 256-bit slot I/O bitmap.
        BoostSharedPtr locked[256]{};
        int32_t        n_locked = 0;
        uint64_t       io_mask[4]{};
        uint32_t       orig_ios = 0u;

        for (int32_t i = 0; i < vec_count; ++i) {
            BoostSharedPtr sp{};
            if (!try_lock_weak(vec_beg[i], sp)) continue;
            auto* tile = reinterpret_cast<uint8_t*>(sp.ptr);
            const uint8_t  slot_idx = tile[0x18u];
            const uint32_t flags    = *reinterpret_cast<const uint32_t*>(tile + 0x1Cu);
            if (static_cast<int32_t>(slot_idx) >= slot_cap) {
                RTDynamicCastVtableCache::sp_release(sp.ctrl);
                for (int32_t k = 0; k < n_locked; ++k) {
                    RTDynamicCastVtableCache::sp_release(locked[k].ctrl);
                }
                return false;
            }
            locked[n_locked++] = sp;

            if (is_read) {
                if ((flags & 4u) != 0u && (flags & 2u) != 0u) {
                    io_mask[slot_idx >> 6] |= (1ULL << (slot_idx & 63));
                    ++orig_ios;
                }
            } else {
                if ((flags & 1u) != 0u) {
                    io_mask[slot_idx >> 6] |= (1ULL << (slot_idx & 63));
                    ++orig_ios;
                }
            }
        }

        // Pass 2: Execute minimal coalesced contiguous-run I/Os via CSP's exact SwapRead/SwapWrite!
        int32_t all_ok = 1;
        int32_t n_runs = 0;
        if (orig_ios > 0u) {
            SwapIoRun runs[256]{};
            n_runs = coalesce_slot_runs(io_mask, slot_cap, runs, 256);

            SwapViewInner inner{ pwfile, file_base, total_bytes, 0u };
            SwapView      view{ pwfile, &inner };

            for (int32_t r = 0; r < n_runs; ++r) {
                const int64_t  rel_off = static_cast<int64_t>(runs[r].start_slot) * static_cast<int64_t>(slot_bytes);
                const uint32_t nbytes  = static_cast<uint32_t>(runs[r].slot_count) * static_cast<uint32_t>(slot_bytes);
                int32_t ok = 0;
                if (is_read) {
                    ok = fn_swap_read_(&view, slab_buf + rel_off, rel_off, nbytes);
                } else {
                    ok = fn_swap_write_(&view, slab_buf + rel_off, rel_off, nbytes);
                }
                if (ok == 0) all_ok = 0;
            }
        }

        // Pass 3: Update slot flags bit-identically to stock CSP & release strong refs.
        for (int32_t k = 0; k < n_locked; ++k) {
            auto* tile = reinterpret_cast<uint8_t*>(locked[k].ptr);
            auto* fl   = reinterpret_cast<uint32_t*>(tile + 0x1Cu);
            if (is_read) {
                *fl &= ~4u;
            } else {
                uint32_t f = *fl;
                if (f & 1u) f &= ~1u;
                *fl = f | 4u;
            }
            RTDynamicCastVtableCache::sp_release(locked[k].ctrl);
        }

        if (is_read) {
            in_slabs_.fetch_add(1ULL, std::memory_order_relaxed);
            in_orig_ios_.fetch_add(orig_ios, std::memory_order_relaxed);
            in_coalesced_ios_.fetch_add(static_cast<uint64_t>(n_runs), std::memory_order_relaxed);
        } else {
            out_slabs_.fetch_add(1ULL, std::memory_order_relaxed);
            out_orig_ios_.fetch_add(orig_ios, std::memory_order_relaxed);
            out_coalesced_ios_.fetch_add(static_cast<uint64_t>(n_runs), std::memory_order_relaxed);
        }

        out_res = all_ok;
        return true;
    }

    bool try_coalesced_io_seh(void* slab, void* pwfile, bool is_read, int32_t& out_res) noexcept {
        __try {
            return try_coalesced_io_impl(slab, pwfile, is_read, out_res);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    SwapViewReadFn        fn_swap_read_  = nullptr;
    SwapViewWriteFn       fn_swap_write_ = nullptr;
    std::atomic<uint64_t> in_slabs_{0};
    std::atomic<uint64_t> in_orig_ios_{0};
    std::atomic<uint64_t> in_coalesced_ios_{0};
    std::atomic<uint64_t> out_slabs_{0};
    std::atomic<uint64_t> out_orig_ios_{0};
    std::atomic<uint64_t> out_coalesced_ios_{0};
    std::atomic<uint64_t> fallbacks_{0};
};

} // namespace csp_turbo
