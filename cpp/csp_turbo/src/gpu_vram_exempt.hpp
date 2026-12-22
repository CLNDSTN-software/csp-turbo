#pragma once
// ============================================================================
// Dedicated-VRAM exemption for CSP's QuerySystemAndProcessMemory (0x142193D20 on 5.2.1.0)
//
// WDDM charges every D3D11_USAGE_DEFAULT texture of the process (Engine 82 arenas, the Engine 83
// Timeline, the presenter swapchain / mirror) into GetProcessMemoryInfo().PrivateUsage. CSP's
// TileSlabManager::MemCheck (0x14349D730 -> 0x14217A2A0 -> 0x142193D20) compares that PrivateUsage
// against its RAM cap, so dedicated GPU memory that never touches system RAM made CSP believe it was
// over its limit (SWP_0 swapping) and crushed Engine 82's auto budget to its 512 MB floor.
//
// The detour calls the original, then subtracts the bytes that provably live in dedicated VRAM:
//   raw = (E82 ledger residue - staging + E83 VRAM + presenter VRAM) * 1.25 (WDDM commit ratio),
//   clamped to IDXGIAdapter3::QueryVideoMemoryInfo(LOCAL).CurrentUsage (never a byte of CPU RAM),
//   tapered by free physical RAM: < 1536 MB -> 0, 1536..3072 MB -> linear, >= 3072 MB -> full,
//   and never more than PrivateUsage itself. Stock Mode / hook inactive -> exact passthrough.
// Integrated graphics have no memory of their own: their "local" segment is system RAM, so nothing is exempted.
//
// Output layout of QuerySystemAndProcessMemory(out) (verified from disassembly):
//   +0x00 ullTotalPhys  +0x08 ullAvailPhys  +0x10 ullTotalVirtual  +0x18 ullAvailVirtual
//   +0x20 PrivateUsage  +0x28 dwMemoryLoad  +0x2C (TotalVirt - AvailVirt) >> 20
// ============================================================================

#include <windows.h>
#include <d3d11.h>
#include <d3d11_3.h>
#include <dxgi1_4.h>

#include <atomic>
#include <cstdint>

namespace csp_turbo::vram_exempt {

static constexpr uint64_t kTaperLoBytes   = 1536ULL << 20; // below: exempt nothing (real RAM pressure)
static constexpr uint64_t kTaperHiBytes   = 3072ULL << 20; // above: full exemption
static constexpr uint64_t kIntegratedMaxDedicated = 512ULL << 20; // less memory of its own than this: integrated graphics
static constexpr size_t   kOffAvailPhys   = 0x08u;
static constexpr size_t   kOffPrivUsage   = 0x20u;

inline uint64_t sat_add(uint64_t a, uint64_t b) noexcept { return (a > UINT64_MAX - b) ? UINT64_MAX : (a + b); }

// Pure: Microsoft's software renderer (Basic Render Driver / WARP). It answers as a normal adapter.
inline bool is_software_adapter(uint32_t vendor_id, uint32_t device_id, uint32_t desc1_flags) noexcept {
    return (desc1_flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u || (vendor_id == 0x1414u && device_id == 0x008Cu);
}

// Pure: does this adapter's video memory come out of system RAM? The driver's own answer when it gives one.
inline bool is_unified_memory(bool uma_known, bool uma, uint64_t dedicated_bytes) noexcept {
    return uma_known ? uma : dedicated_bytes < kIntegratedMaxDedicated;
}

// Pure: four budget polls in a row over the limit Windows gives this process (~1 s at 250 ms) call for giving memory
// back. One poll is noise: another program starting, or our own upload burst.
struct BudgetPressure {
    static constexpr uint32_t kPolls = 4u;
    uint32_t streak = 0u;
    bool poll(uint64_t budget, uint64_t usage) noexcept {
        if (budget == 0ULL || usage <= budget) { streak = 0u; return false; }
        if (++streak < kPolls) return false;
        streak = 0u;
        return true;
    }
};

// Pure: dedicated-VRAM bytes the process holds, scaled by the WDDM commit ratio (x1.25) and clamped to the
// adapter's measured LOCAL segment usage. dxgi_local_usage == 0 (unknown / WARP / no IDXGIAdapter3) -> 0.
inline uint64_t raw_exempt_bytes(uint64_t e82_bytes, uint64_t e83_bytes, uint64_t presenter_bytes,
                                 uint64_t dxgi_local_usage) noexcept {
    if (dxgi_local_usage == 0ULL) return 0ULL;
    const uint64_t sum    = sat_add(sat_add(e82_bytes, e83_bytes), presenter_bytes);
    const uint64_t scaled = sat_add(sum, sum / 4ULL);
    return (scaled < dxgi_local_usage) ? scaled : dxgi_local_usage;
}

// Pure physical-RAM safety taper (overflow-safe for every 64-bit input).
inline uint64_t taper_for_avail_phys(uint64_t exempt, uint64_t avail_phys) noexcept {
    if (exempt == 0ULL || avail_phys < kTaperLoBytes) return 0ULL;
    if (avail_phys >= kTaperHiBytes) return exempt;
    constexpr uint64_t range = kTaperHiBytes - kTaperLoBytes;
    const uint64_t part = avail_phys - kTaperLoBytes;            // 0 .. range-1
    return (exempt / range) * part + ((exempt % range) * part) / range;
}

// Pure: the PrivateUsage CSP sees. Never below 0, exact passthrough when inactive.
inline uint64_t apply_private_usage(uint64_t priv, uint64_t raw_exempt, uint64_t avail_phys, bool active) noexcept {
    if (!active) return priv;
    const uint64_t e = taper_for_avail_phys(raw_exempt, avail_phys);
    return priv - ((e < priv) ? e : priv);
}

// Shared state (one per DLL generation). All fields are lock-free atomics: the detour runs on any CSP thread.
struct State {
    std::atomic<uint64_t> raw_bytes{0ULL};           // g_gpu_dedicated_vram_exempt_bytes (before the RAM taper)
    std::atomic<uint32_t> hook_active{0u};           // 1 = QuerySystemAndProcessMemory detour installed
    std::atomic<uint64_t> calls{0ULL};               // detour invocations
    std::atomic<uint64_t> applied_last{0ULL};        // bytes subtracted by the last detour call
    std::atomic<uint64_t> applied_max{0ULL};
    std::atomic<uint64_t> dxgi_local_usage{0ULL};    // last IDXGIAdapter3 LOCAL CurrentUsage
    std::atomic<uint64_t> dxgi_local_budget{0ULL};   // last IDXGIAdapter3 LOCAL Budget
    std::atomic<uint64_t> e83_bytes{0ULL};           // Engine 83 Timeline VRAM (stored on the UI thread)
    std::atomic<uint32_t> unified{0u};               // 1 = integrated graphics: video memory is system RAM
    std::atomic<uint64_t> pressure_releases{0ULL};   // Engine 82 pools given back after BudgetPressure
};
inline State& state() noexcept { static State s; return s; }
inline std::atomic<uint64_t>& g_gpu_dedicated_vram_exempt_bytes() noexcept { return state().raw_bytes; }

inline bool hook_active() noexcept { return state().hook_active.load(std::memory_order_relaxed) != 0u; }

inline void note_applied(uint64_t applied) noexcept {
    State& s = state();
    s.calls.fetch_add(1ULL, std::memory_order_relaxed);
    s.applied_last.store(applied, std::memory_order_relaxed);
    uint64_t m = s.applied_max.load(std::memory_order_relaxed);
    while (applied > m && !s.applied_max.compare_exchange_weak(m, applied, std::memory_order_relaxed)) {}
}

// Exemption the mem-pressure monitor and the detour both use right now (raw bytes, RAM-tapered later).
inline uint64_t current_raw() noexcept { return state().raw_bytes.load(std::memory_order_relaxed); }

// Publishes one DXGI LOCAL sample. Integrated graphics report 0 usage: those bytes are RAM and must stay visible to
// CSP's own memory limit.
inline void note_local_sample(uint64_t budget, uint64_t usage, bool unified) noexcept {
    State& s = state();
    s.dxgi_local_budget.store(budget, std::memory_order_relaxed);
    s.dxgi_local_usage.store(unified ? 0ULL : usage, std::memory_order_relaxed);
    s.unified.store(unified ? 1u : 0u, std::memory_order_relaxed);
}

// IDXGIAdapter3::QueryVideoMemoryInfo(0, LOCAL) on the adapter that owns `dev`. false = unavailable (no
// IDXGIAdapter3, WARP / software adapter, or the call failed); outputs are then 0. out_unified is set for every
// hardware adapter, whether or not the query itself works.
inline bool query_local_video_memory(ID3D11Device* dev, uint64_t& out_budget, uint64_t& out_usage, bool& out_unified) noexcept {
    out_budget  = 0ULL;
    out_usage   = 0ULL;
    out_unified = false;
    if (!dev) return false;
    bool ok = false;
    IDXGIDevice* dxgi_dev = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) && dxgi_dev) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&ad)) && ad) {
            DXGI_ADAPTER_DESC desc{};
            const bool software = FAILED(ad->GetDesc(&desc)) || is_software_adapter(desc.VendorId, desc.DeviceId, 0u);
            if (!software) {
                D3D11_FEATURE_DATA_D3D11_OPTIONS2 o2{};
                const bool known = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &o2, sizeof(o2)));
                out_unified = is_unified_memory(known, o2.UnifiedMemoryArchitecture != FALSE, desc.DedicatedVideoMemory);
            }
            IDXGIAdapter3* ad3 = nullptr;
            if (!software && SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3))) && ad3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                    out_budget = vmi.Budget;
                    out_usage  = vmi.CurrentUsage;
                    ok = true;
                }
                ad3->Release();
            }
            ad->Release();
        }
        dxgi_dev->Release();
    }
    return ok;
}

// Recomputes the shared raw exemption from the engines' live VRAM and the last DXGI measurement.
inline uint64_t update_raw(uint64_t e82_bytes, uint64_t e83_bytes, uint64_t presenter_bytes) noexcept {
    const uint64_t raw = raw_exempt_bytes(e82_bytes, e83_bytes, presenter_bytes,
                                          state().dxgi_local_usage.load(std::memory_order_relaxed));
    state().raw_bytes.store(raw, std::memory_order_relaxed);
    return raw;
}

} // namespace csp_turbo::vram_exempt
