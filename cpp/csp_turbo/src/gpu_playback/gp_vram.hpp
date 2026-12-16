#pragma once

// Engine 82 PR 1B: VRAM ledger + RAII GPU allocations (I-VRAM-ORDER, I-TEARDOWN).
//
// This is the ONLY file under gpu_playback/ allowed to call ID3D11Device::CreateTexture2D /
// CreateTexture3D / CreateBuffer (enforced by scripts/verify_csp_turbo_dll.py). Every Engine 82 GPU
// allocation is a `GpuTex` / `GpuBuf` that charges its bytes to a `VramLedger` on creation and, on
// release, keeps them charged as a *pending free* until a D3D11_QUERY_EVENT issued after the release
// retires (D3D11 destroys resources lazily, so WDDM keeps them committed until the GPU is done).
//
// Reservation order is fixed when the engine binds a device and never shrinks mid-session:
//   1. fixed-capacity FrameWindow   2. LutBank + ProofLut   3. PagePool arenas (src / memo / mask)
// A budget below `frame + lut + kMinArenaBytes` refuses to arm (BudgetTooSmall -> Stock).

#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

namespace csp_turbo::gp {

inline bool is_device_lost_hr(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG    || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

inline bool is_device_removed(ID3D11Device* dev, HRESULT hr = S_OK) noexcept {
    if (is_device_lost_hr(hr)) return true;
    return dev != nullptr && FAILED(dev->GetDeviceRemovedReason());
}

// Set by DLL_PROCESS_DETACH (dllmain on_dll_process_detach) before static destructors run: RAII GPU
// wrappers then skip COM Release() so nothing calls into D3D11 / the driver under the loader lock
// (I-TEARDOWN). Normal teardown always runs release_all() on the UI thread first.
inline std::atomic<bool> g_vram_process_detaching{ false };

enum class VramCat : uint8_t {
    Frame     = 0u, // FrameWindow composite target (+ mip chain)
    Lut       = 1u, // LutBank / ProofLut (PR 2A+; reserved only in PR 1B)
    Arena     = 2u, // PagePool src / memo / mask arenas
    Buffer    = 3u, // per-frame structured / constant buffers
    Staging   = 4u, // transient readback textures
    Presenter = 5u, // D3D11FlipPresenter mirror / swapchain / strips (external, reported)
    Count     = 6u,
};
static constexpr uint32_t kVramCatCount = static_cast<uint32_t>(VramCat::Count);

// Floor for the PagePool arenas: 2 src slices (32 MB) + 2 memo slices (32 MB) + 2 mask slices (8 MB).
static constexpr uint64_t kMinArenaBytes   = 72ULL << 20;
static constexpr uint32_t kDefaultLutMb    = 32u;

enum class VramPlanStatus : uint8_t {
    Ok             = 0u,
    BudgetTooSmall = 1u,
};

struct VramPlan {
    uint64_t       budget         = 0ULL;
    uint64_t       external       = 0ULL; // bytes already owned outside the engine (presenter)
    uint64_t       frame_reserve  = 0ULL;
    uint64_t       lut_reserve    = 0ULL;
    uint64_t       arena_headroom = 0ULL;
    VramPlanStatus status         = VramPlanStatus::BudgetTooSmall;
    constexpr bool ok() const noexcept { return status == VramPlanStatus::Ok; }
};

// Pure fixed-order reservation plan (I-VRAM-ORDER): external -> frame -> lut -> arenas.
constexpr VramPlan plan_vram_reservations(
    uint64_t budget, uint64_t external, uint64_t frame_reserve, uint64_t lut_reserve
) noexcept {
    VramPlan p{};
    p.budget        = budget;
    p.external      = external;
    p.frame_reserve = frame_reserve;
    p.lut_reserve   = lut_reserve;
    const uint64_t need = external + frame_reserve + lut_reserve + kMinArenaBytes;
    if (budget < need) {
        p.status = VramPlanStatus::BudgetTooSmall;
        p.arena_headroom = 0ULL;
        return p;
    }
    p.arena_headroom = budget - external - frame_reserve - lut_reserve;
    p.status = VramPlanStatus::Ok;
    return p;
}

constexpr uint32_t dxgi_format_bytes(DXGI_FORMAT f) noexcept {
    switch (f) {
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_A8_UNORM:            return 1u;
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:  return 8u;
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:  return 16u;
        default:                              return 4u;
    }
}

constexpr uint32_t full_mip_count(uint32_t w, uint32_t h) noexcept {
    uint32_t m = 1u;
    uint32_t d = (w > h) ? w : h;
    while (d > 1u) { d >>= 1u; ++m; }
    return m;
}

constexpr uint64_t tex2d_bytes(uint32_t w, uint32_t h, uint32_t mip_levels, uint32_t array_size, DXGI_FORMAT fmt) noexcept {
    const uint32_t mips = (mip_levels == 0u) ? full_mip_count(w, h) : mip_levels;
    const uint64_t bpp  = dxgi_format_bytes(fmt);
    uint64_t total = 0ULL;
    for (uint32_t l = 0u; l < mips; ++l) {
        const uint64_t lw = ((w >> l) > 0u) ? (w >> l) : 1u;
        const uint64_t lh = ((h >> l) > 0u) ? (h >> l) : 1u;
        total += lw * lh * bpp;
    }
    return total * ((array_size > 0u) ? array_size : 1u);
}

inline uint64_t tex2d_bytes(const D3D11_TEXTURE2D_DESC& d) noexcept {
    return tex2d_bytes(d.Width, d.Height, d.MipLevels, d.ArraySize, d.Format);
}

inline uint64_t tex3d_bytes(const D3D11_TEXTURE3D_DESC& d) noexcept {
    const uint32_t mips = (d.MipLevels == 0u) ? full_mip_count(std::max<uint32_t>(d.Width, d.Height), d.Depth) : d.MipLevels;
    uint64_t total = 0ULL;
    for (uint32_t l = 0u; l < mips; ++l) {
        const uint64_t lw = std::max<uint64_t>(1u, d.Width >> l);
        const uint64_t lh = std::max<uint64_t>(1u, d.Height >> l);
        const uint64_t ld = std::max<uint64_t>(1u, d.Depth >> l);
        total += lw * lh * ld * dxgi_format_bytes(d.Format);
    }
    return total;
}

// ============================================================================
// VramLedger: live + fence-pending byte accounting per category
// ============================================================================

class VramLedger {
public:
    VramLedger() = default;
    VramLedger(const VramLedger&) = delete;
    VramLedger& operator=(const VramLedger&) = delete;
    ~VramLedger() {
        if (!g_vram_process_detaching.load(std::memory_order_acquire)) drop_queries();
    }

    // D3D11 fence binding (optional: a ledger without a context retires frees via retire_through()).
    void bind(ID3D11Device* dev, ID3D11DeviceContext* ctx) noexcept {
        dev_ = dev;
        ctx_ = ctx;
    }

    void set_plan(const VramPlan& p) noexcept { plan_ = p; }
    const VramPlan& plan() const noexcept { return plan_; }

    void charge(VramCat c, uint64_t bytes) noexcept {
        live_[idx(c)] += bytes;
    }

    // Release `bytes` from `c`: they stay charged as pending until the next issued fence retires.
    void release_deferred(VramCat c, uint64_t bytes) noexcept {
        const uint32_t i = idx(c);
        const uint64_t b = std::min<uint64_t>(bytes, live_[i]);
        live_[i] -= b;
        if (b == 0ULL) return;
        unfenced_[i] += b;
        unfenced_total_ += b;
    }

    // External (non-owned) bytes, e.g. the presenter's mirror + swapchain. Replaces the previous value.
    void set_external(VramCat c, uint64_t bytes) noexcept { live_[idx(c)] = bytes; }

    // Issue one D3D11_QUERY_EVENT covering every release since the previous fence. Without a bound
    // context the batch is tagged with a synthetic serial that retire_through() completes.
    uint64_t fence_pending() noexcept {
        if (unfenced_total_ == 0ULL) return last_serial_;
        Pending pb{};
        pb.serial = ++last_serial_;
        for (uint32_t i = 0u; i < kVramCatCount; ++i) {
            pb.bytes[i] = unfenced_[i];
            unfenced_[i] = 0ULL;
        }
        pb.total = unfenced_total_;
        unfenced_total_ = 0ULL;
        if (dev_ && ctx_) {
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (SUCCEEDED(dev_->CreateQuery(&qd, &pb.query)) && pb.query) {
                ctx_->End(pb.query);
                ctx_->Flush();
            }
        }
        pending_.push_back(pb);
        pending_total_ += pb.total;
        return pb.serial;
    }

    // Poll fences in issue order (never blocks). Returns bytes retired.
    uint64_t poll() noexcept {
        uint64_t retired = 0ULL;
        while (!pending_.empty()) {
            Pending& pb = pending_.front();
            if (pb.query) {
                if (!ctx_) break;
                const HRESULT hr = ctx_->GetData(pb.query, nullptr, 0u, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (hr != S_OK) break;
            } else if (dev_ && ctx_) {
                // CreateQuery failed for this batch: nothing to wait on, the Flush() already ran.
            } else {
                break; // synthetic serial: wait for retire_through()
            }
            retired += retire_front();
        }
        return retired;
    }

    // Pure/headless: retire every pending batch whose serial <= `serial`.
    uint64_t retire_through(uint64_t serial) noexcept {
        uint64_t retired = 0ULL;
        while (!pending_.empty() && pending_.front().serial <= serial) retired += retire_front();
        return retired;
    }

    // Teardown (UI thread, never under the loader lock): fence everything, spin-poll up to
    // `timeout_ms`, then force-retire (the device is flushed/released by the caller anyway).
    // `timeout_ms` bounds the UI-thread wait (keep it within the 2 ms micro-budget); QPC-timed.
    void drain(uint32_t timeout_ms) noexcept {
        fence_pending();
        LARGE_INTEGER f{}, t0{}, t1{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        const int64_t limit = (f.QuadPart > 0) ? (f.QuadPart * static_cast<int64_t>(timeout_ms)) / 1000 : 0;
        while (!pending_.empty()) {
            poll();
            if (pending_.empty()) break;
            QueryPerformanceCounter(&t1);
            if (t1.QuadPart - t0.QuadPart >= limit) break;
            if (ctx_) ctx_->Flush();
            SwitchToThread();
        }
        while (!pending_.empty()) retire_front();
    }

    // Drop all fences (device lost / unbound): pending bytes are retired immediately.
    void forget_device() noexcept {
        drain(0u);
        dev_ = nullptr;
        ctx_ = nullptr;
    }

    uint64_t live(VramCat c) const noexcept { return live_[idx(c)]; }
    uint64_t pending_bytes() const noexcept { return pending_total_ + unfenced_total_; }
    uint64_t pending_count() const noexcept { return static_cast<uint64_t>(pending_.size()) + (unfenced_total_ ? 1u : 0u); }
    // Engine-owned bytes (excludes the external presenter line).
    uint64_t owned_live() const noexcept {
        uint64_t s = 0ULL;
        for (uint32_t i = 0u; i < kVramCatCount; ++i) {
            if (i != idx(VramCat::Presenter)) s += live_[i];
        }
        return s;
    }
    // Everything still charged: engine live + pending (what WDDM may still commit) + external.
    uint64_t total() const noexcept { return owned_live() + pending_bytes() + live_[idx(VramCat::Presenter)]; }
    // Bytes the engine still holds (live or not yet fence-retired). 0 after release_all + drain.
    uint64_t residue() const noexcept { return owned_live() + pending_bytes(); }

private:
    struct Pending {
        uint64_t      serial = 0ULL;
        uint64_t      total  = 0ULL;
        uint64_t      bytes[kVramCatCount]{};
        ID3D11Query*  query  = nullptr;
    };

    static constexpr uint32_t idx(VramCat c) noexcept { return static_cast<uint32_t>(c); }

    uint64_t retire_front() noexcept {
        Pending pb = pending_.front();
        pending_.erase(pending_.begin());
        if (pb.query) pb.query->Release();
        pending_total_ -= std::min<uint64_t>(pending_total_, pb.total);
        return pb.total;
    }

    void drop_queries() noexcept {
        for (auto& pb : pending_) {
            if (pb.query) { pb.query->Release(); pb.query = nullptr; }
        }
        pending_.clear();
        pending_total_ = 0ULL;
    }

    ID3D11Device*        dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    VramPlan             plan_{};
    uint64_t             live_[kVramCatCount]{};
    uint64_t             unfenced_[kVramCatCount]{};
    uint64_t             unfenced_total_ = 0ULL;
    std::vector<Pending> pending_;
    uint64_t             pending_total_ = 0ULL;
    uint64_t             last_serial_   = 0ULL;
};

// ============================================================================
// RAII allocations (the only CreateTexture2D / CreateTexture3D / CreateBuffer call sites)
// ============================================================================

template <typename T>
class GpuRes {
public:
    GpuRes() = default;
    GpuRes(const GpuRes&) = delete;
    GpuRes& operator=(const GpuRes&) = delete;
    GpuRes(GpuRes&& o) noexcept : res_(o.res_), bytes_(o.bytes_), led_(o.led_), cat_(o.cat_) {
        o.res_ = nullptr; o.bytes_ = 0ULL; o.led_ = nullptr;
    }
    GpuRes& operator=(GpuRes&& o) noexcept {
        if (this != &o) {
            reset();
            res_ = o.res_; bytes_ = o.bytes_; led_ = o.led_; cat_ = o.cat_;
            o.res_ = nullptr; o.bytes_ = 0ULL; o.led_ = nullptr;
        }
        return *this;
    }
    ~GpuRes() {
        if (g_vram_process_detaching.load(std::memory_order_acquire)) { res_ = nullptr; led_ = nullptr; return; }
        reset();
    }

    // Release the COM object now; its bytes stay charged (pending) until the ledger's next fence retires.
    void reset() noexcept {
        if (res_) {
            res_->Release();
            res_ = nullptr;
            if (led_) led_->release_deferred(cat_, bytes_);
        }
        bytes_ = 0ULL;
        led_   = nullptr;
    }

    T*       get()   const noexcept { return res_; }
    uint64_t bytes() const noexcept { return bytes_; }
    HRESULT  last_hr() const noexcept { return last_hr_; }
    explicit operator bool() const noexcept { return res_ != nullptr; }

protected:
    HRESULT last_hr_ = S_OK;
    void adopt(T* r, uint64_t bytes, VramLedger* led, VramCat cat) noexcept {
        reset();
        res_ = r; bytes_ = bytes; led_ = led; cat_ = cat;
        if (led_) led_->charge(cat_, bytes_);
    }

    T*          res_   = nullptr;
    uint64_t    bytes_ = 0ULL;
    VramLedger* led_   = nullptr;
    VramCat     cat_   = VramCat::Buffer;
};

class GpuTex final : public GpuRes<ID3D11Texture2D> {
public:
    bool create(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC& d, const D3D11_SUBRESOURCE_DATA* init,
                VramLedger& led, VramCat cat) noexcept {
        reset();
        if (!dev) return false;
        ID3D11Texture2D* t = nullptr;
        const HRESULT hr = dev->CreateTexture2D(&d, init, &t);
        this->last_hr_ = hr;
        if (FAILED(hr) || !t) return false;
        const uint64_t b = (d.Usage == D3D11_USAGE_STAGING) ? tex2d_bytes(d.Width, d.Height, 1u, d.ArraySize, d.Format)
                                                            : tex2d_bytes(d);
        adopt(t, b, &led, cat);
        return true;
    }
};

class GpuTex3D final : public GpuRes<ID3D11Texture3D> {
public:
    bool create(ID3D11Device* dev, const D3D11_TEXTURE3D_DESC& d, const D3D11_SUBRESOURCE_DATA* init,
                VramLedger& led, VramCat cat) noexcept {
        reset();
        if (!dev) return false;
        ID3D11Texture3D* t = nullptr;
        const HRESULT hr = dev->CreateTexture3D(&d, init, &t);
        this->last_hr_ = hr;
        if (FAILED(hr) || !t) return false;
        adopt(t, tex3d_bytes(d), &led, cat);
        return true;
    }
};

class GpuBuf final : public GpuRes<ID3D11Buffer> {
public:
    bool create(ID3D11Device* dev, const D3D11_BUFFER_DESC& d, const D3D11_SUBRESOURCE_DATA* init,
                VramLedger& led, VramCat cat) noexcept {
        reset();
        if (!dev) return false;
        ID3D11Buffer* b = nullptr;
        const HRESULT hr = dev->CreateBuffer(&d, init, &b);
        this->last_hr_ = hr;
        if (FAILED(hr) || !b) return false;
        adopt(b, d.ByteWidth, &led, cat);
        return true;
    }
};

} // namespace csp_turbo::gp
