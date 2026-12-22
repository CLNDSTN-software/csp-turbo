#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <dcomp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace csp_turbo {

// ============================================================================
// Engine 83 PR 1: shared process-wide DirectComposition owner (CompositionHost).
//
// One IDCompositionDevice per process, one IDCompositionTarget + root container visual per HWND, and
// one visual per CompositionLayer. Canvas (Engine 82 PlaybackLease / Engine 72 ViewportFlip) and the
// future Timeline (Engine 83) mount independently on the same HWND without ever hitting
// DCOMPOSITION_ERROR_WINDOW_ALREADY_COMPOSED (0x88980801) against each other.
//
// Invariants (design 2.1, audit P0-3 / P0-4 / P1-7..P1-12):
//   I1  A layer visual is never AddVisual'd and never Commit()'d before its first successful present.
//   I2  begin_handoff() clears GDI claims while the visual stays mounted, so GDI repaints underneath.
//   I5  plan_gdi_blit() is the single source of truth for GDI vs GPU pixel ownership; a claim only skips
//       GDI when its layer presented the frame tied to this paint (presented_layer_mask) or is in handoff
//       (handoff claims are empty by I2, so nothing is skipped), and only at scale 1.0.
//   P0-3 Unmounting one layer never touches the DComp device, other layers, or the shared D3D11 device.
//        The device is released only when no layer is mounted and no device user is registered.
//   P1-10 0x88980801 is transient (exponential backoff); it never permanently disables composition.
//   P1-11 DXGI_ERROR_DEVICE_REMOVED / RESET unmounts every layer, drops the DComp device and bumps device_gen.
//   P1-12 HandoffLease::finish never calls DwmFlush() (GdiFlush + unmount + Commit only).
//
// All methods are UI-thread only (the canvas blit thread). The backend seam (ICompositionBackend) lets
// csp_turbo_tests.exe run every lifetime test headless with a mock, with no HWND and no DWM.
// ============================================================================

enum class CompositionLayer : uint8_t { Canvas = 0, Timeline = 1, Count };   // enum order IS z-order
constexpr uint32_t kCompositionLayerCount = static_cast<uint32_t>(CompositionLayer::Count);
constexpr uint32_t composition_layer_bit(CompositionLayer l) noexcept { return 1u << static_cast<uint32_t>(l); }

enum class CompositionDeviceUser : uint8_t { Engine72 = 0, Engine82 = 1, Engine83 = 2, Count };
constexpr uint32_t composition_user_bit(CompositionDeviceUser u) noexcept { return 1u << static_cast<uint32_t>(u); }

constexpr HRESULT kDcompErrWindowAlreadyComposed = static_cast<HRESULT>(0x88980801L);

inline bool is_device_lost_hr(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG    || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// ---------------------------------------------------------------------------------------------
// Multi-monitor & DWM composition latch helpers (shared by Engine 82 PlaybackLease & Engine 83).
// Dynamically resolves DwmGetCompositionTimingInfo so dwmapi.lib need not be statically linked.
// ---------------------------------------------------------------------------------------------
inline bool is_non_primary_monitor_hwnd(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) return false;
    HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!hm) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return false;
    return (mi.dwFlags & MONITORINFOF_PRIMARY) == 0u;
}

inline uint64_t target_monitor_period_ms(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) return 17ULL;
    HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!hm) return 17ULL;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return 17ULL;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 17ULL;
    if (dm.dmDisplayFrequency >= 20u && dm.dmDisplayFrequency <= 500u) {
        return (1000ULL + static_cast<uint64_t>(dm.dmDisplayFrequency) - 1ULL) /
               static_cast<uint64_t>(dm.dmDisplayFrequency);
    }
    return 17ULL;
}

inline bool query_dwm_composition_frame(uint64_t& out_cframe) noexcept {
    using DwmTimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static std::atomic<int>         s_inited{0};
    static std::atomic<DwmTimingFn> s_fn{nullptr};
    if (s_inited.load(std::memory_order_acquire) == 0) {
        HMODULE hm = GetModuleHandleW(L"dwmapi.dll");
        if (!hm) hm = LoadLibraryW(L"dwmapi.dll");
        DwmTimingFn fn = hm ? reinterpret_cast<DwmTimingFn>(GetProcAddress(hm, "DwmGetCompositionTimingInfo")) : nullptr;
        s_fn.store(fn, std::memory_order_release);
        s_inited.store(1, std::memory_order_release);
    }
    DwmTimingFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) return false;
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (FAILED(fn(nullptr, &ti)) || ti.cFrame == 0ULL) return false;
    out_cframe = static_cast<uint64_t>(ti.cFrame);
    return true;
}

// Non-blocking 2-compositor-frame settle latch: keeps the DComp overlay mounted until DWM has
// latched the settled GDI backing bitmap AND (on mixed-Hz secondary monitors) at least 2 target
// monitor refresh periods have elapsed so secondary scanout cannot glimpse stale pre-pan GDI tiles.
struct SettleLatchGate {
    bool     armed            = false;
    bool     non_primary      = false;
    uint64_t start_cframe     = 0ULL;
    uint64_t start_ms         = 0ULL;
    uint64_t target_period_ms = 17ULL;
    uint32_t min_cframes      = 2u;
    uint64_t max_wait_ms      = 120ULL;

    void arm(uint64_t now_ms, bool has_cframe, uint64_t cframe, bool is_non_primary, uint64_t mon_period_ms) noexcept {
        armed            = true;
        non_primary      = is_non_primary;
        start_cframe     = has_cframe ? cframe : 0ULL;
        start_ms         = now_ms;
        target_period_ms = (std::max<uint64_t>)(4ULL, (std::min<uint64_t>)(mon_period_ms, 50ULL));
    }

    void reset() noexcept {
        armed        = false;
        non_primary  = false;
        start_cframe = 0ULL;
        start_ms     = 0ULL;
    }

    bool ready(uint64_t now_ms, bool has_cframe, uint64_t cframe) const noexcept {
        if (!armed) return false;
        const uint64_t elapsed = (now_ms >= start_ms) ? (now_ms - start_ms) : 0ULL;
        if (elapsed >= max_wait_ms) return true;
        const uint64_t need_ms = non_primary ? (target_period_ms * 2ULL) : target_period_ms;
        if (start_cframe != 0ULL && has_cframe) {
            const uint64_t df = (cframe >= start_cframe) ? (cframe - start_cframe) : 0ULL;
            return df >= static_cast<uint64_t>(min_cframes) && elapsed >= need_ms;
        }
        return elapsed >= (std::max<uint64_t>)(need_ms, 34ULL);
    }
};

// ---------------------------------------------------------------------------------------------
// RectSet8 + subtract_rects (pure)
// ---------------------------------------------------------------------------------------------
struct RectSet8 {
    RECT    r[8]{};
    uint8_t n = 0;
};

inline bool comp_rect_empty(const RECT& r) noexcept { return r.right <= r.left || r.bottom <= r.top; }
inline bool comp_rect_equal(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
inline RECT comp_rect_intersect(const RECT& a, const RECT& b) noexcept {
    RECT o{ (a.left > b.left) ? a.left : b.left, (a.top > b.top) ? a.top : b.top,
            (a.right < b.right) ? a.right : b.right, (a.bottom < b.bottom) ? a.bottom : b.bottom };
    if (comp_rect_empty(o)) o = RECT{ 0, 0, 0, 0 };
    return o;
}

// Pixel set `from \ union(holes)` as <= 8 disjoint rects. Holes are normalised: inverted or empty holes
// are ignored (treated as empty, never swapped, so a malformed hole can only over-blit, never
// under-blit), holes are clipped to `from`, and overlapping or adjacent holes are fine. Each hole splits
// every intersecting piece into top / bottom / left / right strips (the exact order and shape of
// compute_d3d11_perimeter_strips for a single hole). If more than 8 pieces would be needed, the result is
// exactly {from}: a superset that never blits outside `from` and never under-blits (audit P1-8c).
// An empty or inverted `from` yields n == 0.
inline RectSet8 subtract_rects(const RECT& from, const RECT* holes, size_t hole_count,
                               bool* out_overflowed = nullptr) noexcept {
    if (out_overflowed) *out_overflowed = false;
    RectSet8 cur{};
    if (comp_rect_empty(from)) return cur;
    cur.r[0] = from;
    cur.n = 1;
    if (!holes) return cur;
    for (size_t hi = 0; hi < hole_count; ++hi) {
        const RECT& h0 = holes[hi];
        if (comp_rect_empty(h0)) continue;
        const RECT h = comp_rect_intersect(h0, from);
        if (comp_rect_empty(h)) continue;
        RectSet8 next{};
        bool ovf = false;
        auto push = [&](LONG l, LONG t, LONG r, LONG b) noexcept {
            if (r <= l || b <= t) return;
            if (next.n >= 8u) { ovf = true; return; }
            next.r[next.n++] = RECT{ l, t, r, b };
        };
        for (uint8_t ci = 0; ci < cur.n && !ovf; ++ci) {
            const RECT& c = cur.r[ci];
            const RECT i = comp_rect_intersect(c, h);
            if (comp_rect_empty(i)) { push(c.left, c.top, c.right, c.bottom); continue; }
            push(c.left,  c.top,    c.right, i.top);     // top
            push(c.left,  i.bottom, c.right, c.bottom);  // bottom
            push(c.left,  i.top,    i.left,  i.bottom);  // left
            push(i.right, i.top,    c.right, i.bottom);  // right
        }
        if (ovf) {
            RectSet8 full{};
            full.r[0] = from;
            full.n = 1;
            if (out_overflowed) *out_overflowed = true;
            return full;
        }
        cur = next;
        if (cur.n == 0) break;
    }
    return cur;
}

// ---------------------------------------------------------------------------------------------
// Cross-engine present coordination under an external Present1 limiter (pure).
//
// An in-process DXGI frame limiter (framepacer.dll, RTSS, Special K) caps the TOTAL Present1 rate of the process
// (~60 Hz = 16.67 ms) across every swapchain. Engine 82 (Canvas) and Engine 83 (Timeline) each own a swapchain, so
// two presents in one window blit make the limiter sleep ~16.7 ms inside the second one on the UI thread. With a
// limiter loaded, the Canvas layer keeps priority and is never paced here; the Timeline layer defers its present
// (the deferred frame is flushed by its tick) when the Canvas presents on this very blit, or when any layer
// presented less than kExtLimSlotUs ago. A Timeline frame deferred for kExtLimStarveUs presents anyway (bounded
// cost: at most one limiter slot per kExtLimStarveUs while the Canvas streams at the limiter rate). Without a
// limiter nothing is paced here (full-speed path unchanged).
// ---------------------------------------------------------------------------------------------
constexpr uint64_t kExtLimSlotUs   = 16000ULL;    // 60 Hz limiter slot (16.67 ms) minus scheduling slack
constexpr uint64_t kExtLimStarveUs = 100000ULL;   // a deferred Timeline frame never waits longer than this
// Post-Canvas alignment (Engine 82 Canvas playback streaming under the limiter, e.g. 24 fps): a starved Timeline
// frame no longer fires blindly at the starvation bound (often right before the next Canvas frame, which then slept
// +16.7 ms inside its own Present1 every ~2.4 frames). It presents in the free post-Canvas window instead: at least one
// limiter slot after the last Canvas Present1 (so its own Present1 never sleeps) and at least one slot plus
// kExtLimJitterUs before the predicted next Canvas Present1 (so the Canvas never sleeps). A Canvas cadence with no such
// window (period < 2 slots, e.g. 60 Hz) or no Canvas present for kExtLimCanvasIdleUs keeps the legacy behaviour;
// kExtLimStarveHardUs bounds the wait if the window is never hit.
constexpr uint64_t kExtLimJitterUs     = 2000ULL;
constexpr uint64_t kExtLimCanvasIdleUs = 100000ULL;
constexpr uint64_t kExtLimStarveHardUs = 250000ULL;

inline uint64_t comp_qpc_elapsed_us(uint64_t from_qpc, uint64_t to_qpc, uint64_t qpc_freq) noexcept {
    if (from_qpc == 0ULL || qpc_freq == 0ULL || to_qpc <= from_qpc) return 0ULL;
    const uint64_t d = to_qpc - from_qpc;
    return (d / qpc_freq) * 1000000ULL + ((d % qpc_freq) * 1000000ULL) / qpc_freq;
}

// Pure: does the Canvas cadence leave a free post-Canvas window (>= 2 slots + jitter between Canvas presents)?
constexpr bool canvas_has_post_window(uint64_t canvas_period_us) noexcept {
    return canvas_period_us >= 2ULL * kExtLimSlotUs + kExtLimJitterUs && canvas_period_us < kExtLimCanvasIdleUs;
}
// Pure: may a starved Timeline frame present now? last_canvas_present_qpc / canvas_period_us == 0 -> unknown.
inline bool starved_present_aligned(uint64_t qpc_now, uint64_t qpc_freq, uint64_t pending_since_qpc,
                                    uint64_t last_canvas_present_qpc, uint64_t canvas_period_us,
                                    bool canvas_active_this_blit) noexcept {
    if (pending_since_qpc != 0ULL && qpc_now > pending_since_qpc &&
        comp_qpc_elapsed_us(pending_since_qpc, qpc_now, qpc_freq) >= kExtLimStarveHardUs) {
        return true;                                    // hard bound
    }
    if (last_canvas_present_qpc == 0ULL || qpc_now <= last_canvas_present_qpc) return true;
    const uint64_t since_canvas = comp_qpc_elapsed_us(last_canvas_present_qpc, qpc_now, qpc_freq);
    if (since_canvas >= kExtLimCanvasIdleUs || !canvas_has_post_window(canvas_period_us)) return true; // legacy
    if (canvas_active_this_blit) return false;          // never two Present1 back to back
    return since_canvas >= kExtLimSlotUs && since_canvas + kExtLimSlotUs + kExtLimJitterUs <= canvas_period_us;
}

// true = this layer should NOT call Present1 now (keep the rendered frame pending and flush it later).
// last_any_present_qpc: the most recent successful Present1 of any layer (0 = none yet).
// pending_since_qpc: when this layer's current frame was first deferred (0 = not deferred yet).
// last_canvas_present_qpc / canvas_period_us: the Canvas layer's last Present1 and cadence (0 = unknown -> legacy).
inline bool pace_layer_present(CompositionLayer layer, uint64_t qpc_now, uint64_t qpc_freq, bool ext_limiter,
                               bool canvas_active_this_blit, uint64_t last_any_present_qpc,
                               uint64_t pending_since_qpc, uint64_t last_canvas_present_qpc = 0ULL,
                               uint64_t canvas_period_us = 0ULL) noexcept {
    if (!ext_limiter || layer == CompositionLayer::Canvas || qpc_now == 0ULL || qpc_freq == 0ULL) return false;
    if (pending_since_qpc != 0ULL && qpc_now > pending_since_qpc &&
        comp_qpc_elapsed_us(pending_since_qpc, qpc_now, qpc_freq) >= kExtLimStarveUs) {
        // starvation bound: present (legacy, even if it costs one limiter slot) or wait for the post-Canvas window
        return !starved_present_aligned(qpc_now, qpc_freq, pending_since_qpc, last_canvas_present_qpc, canvas_period_us,
                                        canvas_active_this_blit);
    }
    if (canvas_active_this_blit) return true;   // the Canvas presents on this blit: never two Present1 back to back
    if (last_any_present_qpc == 0ULL || qpc_now <= last_any_present_qpc) return false;
    return comp_qpc_elapsed_us(last_any_present_qpc, qpc_now, qpc_freq) < kExtLimSlotUs;
}

// ---------------------------------------------------------------------------------------------
// Backend seam: opaque handles so a mock can stand in for IDComposition* in headless tests.
// ---------------------------------------------------------------------------------------------
struct ICompositionBackend {
    virtual ~ICompositionBackend() = default;
    virtual HRESULT  create_device(IUnknown* d3d_device) noexcept = 0;
    virtual void     release_device() noexcept = 0;
    virtual HRESULT  create_target(HWND hwnd, void** out_target) noexcept = 0;
    virtual void     release_target(void* target) noexcept = 0;
    virtual HRESULT  create_visual(void** out_visual) noexcept = 0;
    virtual void     release_visual(void* visual) noexcept = 0;
    virtual HRESULT  set_root(void* target, void* visual) noexcept = 0;
    virtual HRESULT  add_visual(void* parent, void* child, BOOL insert_above, void* reference) noexcept = 0;
    virtual HRESULT  remove_visual(void* parent, void* child) noexcept = 0;
    virtual HRESULT  set_content(void* visual, IUnknown* content) noexcept = 0;
    virtual HRESULT  set_offset(void* visual, float x, float y) noexcept = 0;
    virtual HRESULT  commit() noexcept = 0;
    virtual HRESULT  frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) noexcept = 0;
    virtual void     gdi_flush() noexcept = 0;
    virtual void     dwm_flush() noexcept = 0;   // never called on any lease path (P1-12); kept for an explicit danger-zone gate
    virtual uint64_t now_ms() noexcept = 0;
};

// Real DirectComposition backend (dcomp.dll loaded lazily; never unloaded, never touched in static dtors).
class DCompBackend final : public ICompositionBackend {
public:
    HRESULT create_device(IUnknown* d3d_device) noexcept override {
        if (dev_) return S_OK;
        if (!d3d_device) return E_INVALIDARG;
        if (!h_dcomp_) h_dcomp_ = LoadLibraryW(L"dcomp.dll");
        if (!h_dcomp_) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        using PFN = HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**);
        auto fn = reinterpret_cast<PFN>(GetProcAddress(h_dcomp_, "DCompositionCreateDevice"));
        if (!fn) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        IDXGIDevice* dxgi = nullptr;
        HRESULT hr = d3d_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi));
        if (FAILED(hr) || !dxgi) return FAILED(hr) ? hr : E_NOINTERFACE;
        hr = fn(dxgi, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dev_));
        dxgi->Release();
        if (FAILED(hr) || !dev_) { dev_ = nullptr; return FAILED(hr) ? hr : E_FAIL; }
        return S_OK;
    }
    void release_device() noexcept override {
        if (dev_) { dev_->Release(); dev_ = nullptr; }
    }
    HRESULT create_target(HWND hwnd, void** out_target) noexcept override {
        if (!dev_ || !out_target) return E_UNEXPECTED;
        IDCompositionTarget* t = nullptr;
        // topmost = FALSE -> ABOVE the HWND's own GDI surface, BEHIND all WS_CHILD HWNDs.
        const HRESULT hr = dev_->CreateTargetForHwnd(hwnd, FALSE, &t);
        *out_target = SUCCEEDED(hr) ? t : nullptr;
        return (SUCCEEDED(hr) && !t) ? E_FAIL : hr;
    }
    void release_target(void* target) noexcept override {
        if (target) static_cast<IDCompositionTarget*>(target)->Release();
    }
    HRESULT create_visual(void** out_visual) noexcept override {
        if (!dev_ || !out_visual) return E_UNEXPECTED;
        IDCompositionVisual* v = nullptr;
        const HRESULT hr = dev_->CreateVisual(&v);
        *out_visual = SUCCEEDED(hr) ? v : nullptr;
        return (SUCCEEDED(hr) && !v) ? E_FAIL : hr;
    }
    void release_visual(void* visual) noexcept override {
        if (visual) static_cast<IDCompositionVisual*>(visual)->Release();
    }
    HRESULT set_root(void* target, void* visual) noexcept override {
        if (!target) return E_POINTER;
        return static_cast<IDCompositionTarget*>(target)->SetRoot(static_cast<IDCompositionVisual*>(visual));
    }
    HRESULT add_visual(void* parent, void* child, BOOL insert_above, void* reference) noexcept override {
        if (!parent || !child) return E_POINTER;
        return static_cast<IDCompositionVisual*>(parent)->AddVisual(
            static_cast<IDCompositionVisual*>(child), insert_above, static_cast<IDCompositionVisual*>(reference));
    }
    HRESULT remove_visual(void* parent, void* child) noexcept override {
        if (!parent || !child) return E_POINTER;
        return static_cast<IDCompositionVisual*>(parent)->RemoveVisual(static_cast<IDCompositionVisual*>(child));
    }
    HRESULT set_content(void* visual, IUnknown* content) noexcept override {
        if (!visual) return E_POINTER;
        return static_cast<IDCompositionVisual*>(visual)->SetContent(content);
    }
    HRESULT set_offset(void* visual, float x, float y) noexcept override {
        if (!visual) return E_POINTER;
        auto* v = static_cast<IDCompositionVisual*>(visual);
        const HRESULT hx = v->SetOffsetX(x);
        const HRESULT hy = v->SetOffsetY(y);
        return FAILED(hx) ? hx : hy;
    }
    HRESULT commit() noexcept override {
        return dev_ ? dev_->Commit() : E_UNEXPECTED;
    }
    HRESULT frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) noexcept override {
        return (dev_ && out) ? dev_->GetFrameStatistics(out) : E_UNEXPECTED;
    }
    void     gdi_flush() noexcept override { GdiFlush(); }
    void     dwm_flush() noexcept override { /* deliberately a no-op: no blocking DwmFlush on the UI thread (P1-12) */ }
    uint64_t now_ms() noexcept override { return GetTickCount64(); }

private:
    HMODULE              h_dcomp_ = nullptr;
    IDCompositionDevice* dev_     = nullptr;
};

class CompositionHost;
class HandoffLease;

// ---------------------------------------------------------------------------------------------
// VisualLease: move-only handle to one acquired layer slot. Becomes stale (valid() == false) when the
// host force-unmounts the layer (HWND destroy, device loss, unmount_all); every call on a stale lease
// is a no-op, so the owner can always release it unconditionally.
// ---------------------------------------------------------------------------------------------
class VisualLease {
public:
    VisualLease() noexcept = default;
    VisualLease(const VisualLease&) = delete;
    VisualLease& operator=(const VisualLease&) = delete;
    VisualLease(VisualLease&& o) noexcept : host_(o.host_), layer_(o.layer_), token_(o.token_) { o.host_ = nullptr; }
    VisualLease& operator=(VisualLease&& o) noexcept {
        if (this != &o) {
            reset();
            host_ = o.host_; layer_ = o.layer_; token_ = o.token_;
            o.host_ = nullptr;
        }
        return *this;
    }
    // Teardown-only path (hot-reload / Stock Mode / device loss / HWND destroy): view-invalidate callback
    // (P0-4) + unmount + Commit (Commit skipped under the loader lock).
    ~VisualLease() { reset(); }

    inline bool             valid() const noexcept;
    inline bool             mounted() const noexcept;
    inline HWND             hwnd() const noexcept;
    inline RectSet8         claims() const noexcept;
    CompositionLayer        layer() const noexcept { return layer_; }

    // Call after every successful Present1. The first call mounts (AddVisual) and Commit()s (I1);
    // pending claim growth is applied only here (P1-8b).
    inline HRESULT present() noexcept;
    // Updates offset / claims idempotently. Claims shrink immediately (old intersect new); growth waits for present().
    inline HRESULT reshape(const RECT& place, const RECT* claims, size_t claim_count) noexcept;
    // Clears GDI claims while the visual stays mounted (I2).
    [[nodiscard]] inline HandoffLease begin_handoff() && noexcept;
    // Normal (non-teardown) unmount: no view-invalidate callback; the owner repaints itself.
    inline void release() noexcept;
    // Teardown unmount: invalidate callback + unmount + Commit.
    inline void reset() noexcept;

private:
    friend class CompositionHost;
    friend class HandoffLease;
    VisualLease(CompositionHost* h, CompositionLayer l, uint32_t tok) noexcept : host_(h), layer_(l), token_(tok) {}
    CompositionHost* host_  = nullptr;
    CompositionLayer layer_ = CompositionLayer::Canvas;
    uint32_t         token_ = 0;
};

class HandoffLease {
public:
    HandoffLease() noexcept = default;
    HandoffLease(const HandoffLease&) = delete;
    HandoffLease& operator=(const HandoffLease&) = delete;
    HandoffLease(HandoffLease&& o) noexcept : host_(o.host_), layer_(o.layer_), token_(o.token_) { o.host_ = nullptr; }
    HandoffLease& operator=(HandoffLease&& o) noexcept {
        if (this != &o) {
            teardown();
            host_ = o.host_; layer_ = o.layer_; token_ = o.token_;
            o.host_ = nullptr;
        }
        return *this;
    }
    ~HandoffLease() { teardown(); }

    inline bool valid() const noexcept;
    // Input resumed before settle completed: restore claims and hand back a live VisualLease.
    [[nodiscard]] inline VisualLease resume() && noexcept;
    // GdiFlush + unmount + Commit. Never DwmFlush (P1-12). A second finish() is a no-op.
    inline void finish() && noexcept;
    // P0-4c watchdog: true once the handoff has waited >= timeout_ms for a covering GDI paint.
    inline bool is_watchdog_expired(uint64_t now_ms, uint64_t timeout_ms) const noexcept;

private:
    friend class VisualLease;
    HandoffLease(CompositionHost* h, CompositionLayer l, uint32_t tok) noexcept : host_(h), layer_(l), token_(tok) {}
    inline void teardown() noexcept;
    CompositionHost* host_  = nullptr;
    CompositionLayer layer_ = CompositionLayer::Canvas;
    uint32_t         token_ = 0;
};

static_assert(!std::is_copy_constructible_v<VisualLease>  && std::is_nothrow_move_constructible_v<VisualLease>);
static_assert(!std::is_copy_constructible_v<HandoffLease> && std::is_nothrow_move_constructible_v<HandoffLease>);
static_assert(!std::is_copy_assignable_v<VisualLease>     && !std::is_copy_assignable_v<HandoffLease>);

// ---------------------------------------------------------------------------------------------
// CompositionHost
// ---------------------------------------------------------------------------------------------
class CompositionHost {
public:
    using InvalidateFn = void (*)(void* ctx, HWND hwnd, const RECT& rc);
    static constexpr uint32_t kMaxTargets       = 4u;
    static constexpr uint64_t kBackoffMinMs     = 250ULL;
    static constexpr uint64_t kBackoffMaxMs     = 8000ULL;

    CompositionHost() noexcept : backend_(&default_backend_) {}
    explicit CompositionHost(ICompositionBackend* b) noexcept : backend_(b ? b : &default_backend_) {}
    CompositionHost(const CompositionHost&) = delete;
    CompositionHost& operator=(const CompositionHost&) = delete;
    // No backend calls here: static destruction may run under the loader lock (I-TEARDOWN).
    ~CompositionHost() = default;

    // Only while empty (no device, no targets).
    bool set_backend(ICompositionBackend* b) noexcept {
        if (has_dcomp_device_ || target_count() != 0u) return false;
        backend_ = b ? b : &default_backend_;
        return true;
    }

    // ---- Device-user registry (P0-3) ----
    void register_device_user(CompositionDeviceUser u) noexcept {
        device_users_.fetch_or(composition_user_bit(u), std::memory_order_acq_rel);
    }
    void unregister_device_user(CompositionDeviceUser u) noexcept {
        device_users_.fetch_and(~composition_user_bit(u), std::memory_order_acq_rel);
    }
    bool     has_device_users() const noexcept { return device_users_.load(std::memory_order_acquire) != 0u; }
    bool     has_device_users_except(CompositionDeviceUser u) const noexcept {
        return (device_users_.load(std::memory_order_acquire) & ~composition_user_bit(u)) != 0u;
    }
    uint32_t device_user_mask() const noexcept { return device_users_.load(std::memory_order_acquire); }

    // ---- Queries ----
    // True while any layer holds an acquired slot (visual created, mounted or awaiting its first present).
    bool any_layer_mounted() const noexcept {
        for (uint32_t i = 0; i < kCompositionLayerCount; ++i) if (slots_[i].acquired) return true;
        return false;
    }
    bool layer_acquired(CompositionLayer l) const noexcept { return slot(l).acquired; }
    bool layer_mounted(CompositionLayer l)  const noexcept { return slot(l).acquired && slot(l).mounted; }
    bool layer_in_handoff(CompositionLayer l) const noexcept { return slot(l).acquired && slot(l).handoff; }
    HWND layer_hwnd(CompositionLayer l) const noexcept {
        const Slot& s = slot(l);
        return (s.acquired && s.target_idx < kMaxTargets) ? targets_[s.target_idx].hwnd : nullptr;
    }
    uint32_t target_count() const noexcept {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxTargets; ++i) if (targets_[i].target) ++n;
        return n;
    }
    bool     has_target_for(HWND h) const noexcept { return find_target(h) < kMaxTargets; }
    bool     has_dcomp_device() const noexcept { return has_dcomp_device_; }
    uint64_t device_gen() const noexcept { return device_gen_.load(std::memory_order_acquire); }
    bool     permanently_disabled() const noexcept { return permanently_disabled_; }
    void     allow_retry() noexcept { permanently_disabled_ = false; backoff_ms_ = 0ULL; backoff_until_ms_ = 0ULL; }
    bool     in_backoff() const noexcept {
        return backoff_until_ms_ != 0ULL && backend_->now_ms() < backoff_until_ms_;
    }
    uint64_t backoff_until_ms() const noexcept { return backoff_until_ms_; }
    uint64_t transient_failures() const noexcept { return transient_failures_; }
    uint64_t device_losts() const noexcept { return device_losts_; }
    uint64_t hard_resets() const noexcept { return hard_resets_; }
    uint64_t commits() const noexcept { return commits_; }
    uint64_t target_creates() const noexcept { return target_creates_; }
    uint64_t target_releases() const noexcept { return target_releases_; }
    uint64_t plan_overflows() const noexcept { return plan_overflows_.load(std::memory_order_relaxed); }
    bool     process_detaching() const noexcept { return process_detaching_; }

    // ---- Acquire ----
    // Creates (or reuses) the DComp device bound to d3d_device (keyed by d3d_device_key; a changed key rebuilds
    // the DComp device and every mounted layer, P0-3 step 4), the per-HWND target + root container visual, and
    // the layer visual with `content`. Nothing is added to the tree and nothing is committed until the lease's
    // first present() (I1). On failure the returned lease is invalid and *out_hr carries the reason.
    VisualLease acquire(HWND hwnd, CompositionLayer layer, IUnknown* d3d_device, uint64_t d3d_device_key,
                        IUnknown* content, const RECT& place, const RECT* claims, size_t claim_count,
                        HRESULT* out_hr = nullptr, InvalidateFn invalidate_cb = nullptr,
                        void* invalidate_ctx = nullptr) noexcept {
        auto fail = [&](HRESULT hr) noexcept -> VisualLease { if (out_hr) *out_hr = hr; return VisualLease{}; };
        if (process_detaching_) return fail(E_ABORT);
        if (permanently_disabled_) return fail(E_NOTIMPL);
        if (!hwnd || layer >= CompositionLayer::Count || !content || comp_rect_empty(place)) return fail(E_INVALIDARG);
        if (in_backoff()) return fail(kDcompErrWindowAlreadyComposed);

        // One layer lives in at most one target at a time (P1-10 re-dock): drop any previous slot first.
        // Cross-HWND re-docking frees an orphaned empty target immediately; same-HWND keeps it warm.
        Slot& s = slot(layer);
        if (s.acquired) {
            const HWND old_h = (s.target_idx < kMaxTargets) ? targets_[s.target_idx].hwnd : nullptr;
            unmount_slot(layer, /*invoke_cb=*/false, /*do_commit=*/true, /*release_empty_target=*/(old_h != hwnd));
        }

        if (has_dcomp_device_ && bound_device_key_ != d3d_device_key) {
            unmount_all_impl(/*invoke_cb=*/true, /*do_commit=*/true);
            release_dcomp_device();
        }
        if (!has_dcomp_device_) {
            const HRESULT hr = backend_->create_device(d3d_device);
            if (FAILED(hr)) {
                if (hr == HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND)) {
                    permanently_disabled_ = true;
                }
                return fail(hr);
            }
            has_dcomp_device_ = true;
            bound_device_key_ = d3d_device_key;
        }

        uint32_t ti = find_target(hwnd);
        bool new_target = false;
        if (ti >= kMaxTargets) {
            ti = free_target_index();
            if (ti >= kMaxTargets) return fail(E_OUTOFMEMORY);
            void* t = nullptr;
            HRESULT hr = backend_->create_target(hwnd, &t);
            if (FAILED(hr) || !t) {
                if (hr == kDcompErrWindowAlreadyComposed) note_transient_failure();
                if (is_device_lost_hr(hr)) on_device_lost();
                return fail(FAILED(hr) ? hr : E_FAIL);
            }
            void* root = nullptr;
            hr = backend_->create_visual(&root);
            if (FAILED(hr) || !root) {
                backend_->release_target(t);
                return fail(FAILED(hr) ? hr : E_FAIL);
            }
            hr = backend_->set_root(t, root);   // uncommitted: invisible until a layer's first present (I1)
            if (FAILED(hr)) {
                backend_->release_visual(root);
                backend_->release_target(t);
                return fail(hr);
            }
            targets_[ti] = Target{ hwnd, t, root, 0u };
            ++target_creates_;
            new_target = true;
        }

        void* v = nullptr;
        HRESULT hr = backend_->create_visual(&v);
        if (SUCCEEDED(hr) && v) hr = backend_->set_content(v, content);
        if (SUCCEEDED(hr) && v) hr = backend_->set_offset(v, static_cast<float>(place.left), static_cast<float>(place.top));
        if (FAILED(hr) || !v) {
            if (v) backend_->release_visual(v);
            if (new_target) release_target_slot(ti, /*do_commit=*/false);
            return fail(FAILED(hr) ? hr : E_FAIL);
        }

        backoff_ms_ = 0ULL;
        backoff_until_ms_ = 0ULL;
        const uint32_t tok = ++token_counter_;
        s = Slot{};
        s.acquired   = true;
        s.target_idx = static_cast<uint8_t>(ti);
        s.visual     = v;
        s.place      = place;
        s.pending    = make_claims(claims, claim_count);
        s.has_pending = true;
        s.token      = tok;
        s.cb         = invalidate_cb;
        s.cb_ctx     = invalidate_ctx;
        targets_[ti].layer_mask |= composition_layer_bit(layer);
        if (out_hr) *out_hr = S_OK;
        return VisualLease{ this, layer, tok };
    }

    // ---- GDI planning (I5 / P1-7) ----
    RectSet8 plan_gdi_blit(HWND hwnd, const RECT& blit_rc, uint32_t presented_layer_mask, double scale) const noexcept {
        RectSet8 out{};
        if (comp_rect_empty(blit_rc)) return out;
        out.r[0] = blit_rc;
        out.n = 1;
        if (!(std::fabs(scale - 1.0) < 1e-6)) return out;
        const uint32_t ti = find_target(hwnd);
        if (ti >= kMaxTargets) return out;
        RECT holes[kCompositionLayerCount * 8u]{};
        size_t nh = 0;
        for (uint32_t li = 0; li < kCompositionLayerCount; ++li) {
            const Slot& s = slots_[li];
            if (!s.acquired || !s.mounted || s.target_idx != ti) continue;
            if ((presented_layer_mask & (1u << li)) == 0u && !s.handoff) continue;
            for (uint8_t k = 0; k < s.claims.n; ++k) holes[nh++] = s.claims.r[k];   // handoff claims are empty (I2)
        }
        if (nh == 0) return out;
        bool ovf = false;
        out = subtract_rects(blit_rc, holes, nh, &ovf);
        if (ovf) plan_overflows_.fetch_add(1, std::memory_order_relaxed);
        return out;
    }

    // ---- Lifetime ----
    // P1-10: release every layer and the target on hwnd immediately, before the original DestroyWindow.
    void on_hwnd_destroy(HWND hwnd) noexcept {
        if (process_detaching_ || !hwnd) return;
        const uint32_t ti = find_target(hwnd);
        if (ti >= kMaxTargets) return;
        for (uint32_t li = 0; li < kCompositionLayerCount; ++li) {
            if (slots_[li].acquired && slots_[li].target_idx == ti) {
                unmount_slot(static_cast<CompositionLayer>(li), /*invoke_cb=*/false, /*do_commit=*/false);
            }
        }
        if (targets_[ti].target) release_target_slot(ti, /*do_commit=*/false);
        do_commit();
    }

    // Force-unmount one layer (teardown semantics: invalidate callback + Commit).
    void unmount_layer(CompositionLayer l) noexcept {
        if (process_detaching_ || l >= CompositionLayer::Count) return;
        unmount_slot(l, /*invoke_cb=*/true, /*do_commit=*/true);
    }

    // P0-3 step 5: Stock Mode / gen_cb_on_deactivate / DLL detach. Unmounts every layer (view-invalidate
    // callbacks run, P0-4), releases every target and the DComp device. Never Commit()s under the loader lock.
    void unmount_all(bool under_loader_lock) noexcept {
        if (process_detaching_) return;
        unmount_all_impl(/*invoke_cb=*/true, /*do_commit=*/!under_loader_lock);   // P0-4: views always re-invalidated
        release_dcomp_device();
        backoff_ms_ = 0ULL;
        backoff_until_ms_ = 0ULL;
    }

    // P1-11: device removed / reset. Unmounts everything, drops the DComp device, bumps device_gen; the next
    // acquire() rebuilds lazily.
    void on_device_lost() noexcept {
        if (process_detaching_) return;
        unmount_all_impl(/*invoke_cb=*/true, /*do_commit=*/false);
        release_dcomp_device();
        device_gen_.fetch_add(1ULL, std::memory_order_acq_rel);
        ++device_losts_;
    }

    // Routes a Present1 / Commit / ResizeBuffers HRESULT; returns true when it was a device loss (handled).
    bool report_hr(HRESULT hr) noexcept {
        if (!is_device_lost_hr(hr)) return false;
        on_device_lost();
        return true;
    }

    // P0-3 (ii): when the owner of the shared D3D11 device releases it, an idle DComp device (no layer
    // acquired) releases all kept-warm idle targets and drops the DComp device so its IDXGIDevice reference
    // never pins the old D3D11 device (Issue #80 PrivateUsage leak). Returns false while any layer is acquired.
    bool release_device_if_idle() noexcept {
        if (process_detaching_) return false;
        if (any_layer_mounted()) return false;
        bool released_any = false;
        for (uint32_t ti = 0; ti < kMaxTargets; ++ti) {
            if (targets_[ti].target) {
                release_target_slot(ti, /*do_commit=*/false);
                released_any = true;
            }
        }
        if (released_any) do_commit();
        release_dcomp_device();
        return true;
    }

    // Called by a process-terminating DLL detach: every later call becomes a no-op (no COM under the loader lock).
    void mark_process_detaching() noexcept { process_detaching_ = true; }

    HRESULT frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) const noexcept {
        if (!has_dcomp_device_ || process_detaching_) return E_UNEXPECTED;
        return backend_->frame_statistics(out);
    }

    // ---- Cross-engine present coordination (external Present1 limiter; see pace_layer_present) ----
    // Every successful Present1 of a layer's swapchain reports here (UI thread; atomics for telemetry readers).
    void record_present_qpc(uint64_t qpc_now, CompositionLayer layer) noexcept {
        if (qpc_now == 0ULL || layer >= CompositionLayer::Count) return;
        if (layer == CompositionLayer::Canvas) {
            const uint64_t prev = last_layer_present_qpc_[static_cast<uint32_t>(layer)].load(std::memory_order_acquire);
            uint64_t f = qpc_freq_.load(std::memory_order_relaxed);
            if (f == 0ULL) {
                LARGE_INTEGER lf{};
                QueryPerformanceFrequency(&lf);
                f = (lf.QuadPart > 0) ? static_cast<uint64_t>(lf.QuadPart) : 10000000ULL;
                qpc_freq_.store(f, std::memory_order_relaxed);
            }
            canvas_period_us_.store((prev != 0ULL && qpc_now > prev) ? comp_qpc_elapsed_us(prev, qpc_now, f) : 0ULL,
                                    std::memory_order_release);
        }
        last_any_present_qpc_.store(qpc_now, std::memory_order_release);
        last_layer_present_qpc_[static_cast<uint32_t>(layer)].store(qpc_now, std::memory_order_release);
    }
    // Interval between the last two Canvas Present1 calls (us; 0 = fewer than two yet).
    uint64_t canvas_period_us() const noexcept { return canvas_period_us_.load(std::memory_order_acquire); }
    // Test seam: QPC frequency used for the Canvas cadence (headless simulations use a 10 MHz clock).
    void debug_set_qpc_freq(uint64_t f) noexcept { qpc_freq_.store(f, std::memory_order_relaxed); }
    uint64_t last_any_present_qpc() const noexcept { return last_any_present_qpc_.load(std::memory_order_acquire); }
    uint64_t last_layer_present_qpc(CompositionLayer layer) const noexcept {
        return (layer < CompositionLayer::Count)
            ? last_layer_present_qpc_[static_cast<uint32_t>(layer)].load(std::memory_order_acquire) : 0ULL;
    }
    bool should_pace_layer_present(CompositionLayer layer, uint64_t qpc_now, uint64_t qpc_freq, bool ext_limiter,
                                   bool canvas_active_this_blit, uint64_t pending_since_qpc = 0ULL) const noexcept {
        return pace_layer_present(layer, qpc_now, qpc_freq, ext_limiter, canvas_active_this_blit,
                                  last_any_present_qpc(), pending_since_qpc,
                                  last_layer_present_qpc(CompositionLayer::Canvas), canvas_period_us());
    }

private:
    friend class VisualLease;
    friend class HandoffLease;

    struct Slot {
        bool         acquired    = false;
        bool         mounted     = false;
        bool         handoff     = false;
        bool         has_pending = false;
        uint8_t      target_idx  = 0xFFu;
        void*        visual      = nullptr;
        RECT         place{};
        RectSet8     claims{};
        RectSet8     pending{};
        RectSet8     saved{};
        uint32_t     token       = 0;
        uint64_t     handoff_start_ms = 0ULL;
        InvalidateFn cb          = nullptr;
        void*        cb_ctx      = nullptr;
    };
    struct Target {
        HWND     hwnd       = nullptr;
        void*    target     = nullptr;
        void*    root       = nullptr;
        uint32_t layer_mask = 0u;
    };

    Slot&       slot(CompositionLayer l) noexcept       { return slots_[static_cast<uint32_t>(l) % kCompositionLayerCount]; }
    const Slot& slot(CompositionLayer l) const noexcept { return slots_[static_cast<uint32_t>(l) % kCompositionLayerCount]; }

    bool token_ok(CompositionLayer l, uint32_t tok) const noexcept {
        if (process_detaching_ || l >= CompositionLayer::Count) return false;
        const Slot& s = slot(l);
        return s.acquired && s.token == tok;
    }

    uint32_t find_target(HWND h) const noexcept {
        if (!h) return kMaxTargets;
        for (uint32_t i = 0; i < kMaxTargets; ++i) if (targets_[i].target && targets_[i].hwnd == h) return i;
        return kMaxTargets;
    }
    uint32_t free_target_index() noexcept {
        for (uint32_t i = 0; i < kMaxTargets; ++i) if (!targets_[i].target) return i;
        for (uint32_t i = 0; i < kMaxTargets; ++i) {
            if (targets_[i].target && targets_[i].layer_mask == 0u) {
                release_target_slot(i, /*commit_now=*/true);
                return i;
            }
        }
        return kMaxTargets;
    }

    static RectSet8 make_claims(const RECT* claims, size_t n) noexcept {
        RectSet8 out{};
        if (!claims) return out;
        for (size_t i = 0; i < n; ++i) {
            if (comp_rect_empty(claims[i])) continue;
            if (out.n >= 8u) { out.n = 0; return out; }   // > 8 claims: claim nothing (over-blit, never under-blit)
            out.r[out.n++] = claims[i];
        }
        return out;
    }
    // Pairwise intersection of two claim sets; overflow -> empty (safe: GDI blits more, never less).
    static RectSet8 intersect_claims(const RectSet8& a, const RectSet8& b) noexcept {
        RectSet8 out{};
        for (uint8_t i = 0; i < a.n; ++i) {
            for (uint8_t j = 0; j < b.n; ++j) {
                const RECT x = comp_rect_intersect(a.r[i], b.r[j]);
                if (comp_rect_empty(x)) continue;
                if (out.n >= 8u) { out.n = 0; return out; }
                out.r[out.n++] = x;
            }
        }
        return out;
    }
    static bool claims_equal(const RectSet8& a, const RectSet8& b) noexcept {
        if (a.n != b.n) return false;
        for (uint8_t i = 0; i < a.n; ++i) if (!comp_rect_equal(a.r[i], b.r[i])) return false;
        return true;
    }

    HRESULT do_commit() noexcept {
        if (process_detaching_ || !has_dcomp_device_) return S_OK;
        const HRESULT hr = backend_->commit();
        ++commits_;
        if (is_device_lost_hr(hr)) on_device_lost();
        return hr;
    }

    // Windows refused to take a layer down (RemoveVisual or Commit failed without a device loss). Our bookkeeping says
    // the layer is gone, so it would float over the window with its last picture until the program closes. Releasing
    // the targets and the DComp device is the one removal that needs no further successful Commit.
    void drop_everything_after_failed_removal() noexcept {
        ++hard_resets_;
        unmount_all_impl(/*invoke_cb=*/true, /*do_commit=*/false);
        release_dcomp_device();
    }

    void note_transient_failure() noexcept {
        ++transient_failures_;
        backoff_ms_ = (backoff_ms_ == 0ULL) ? kBackoffMinMs : ((backoff_ms_ * 2ULL > kBackoffMaxMs) ? kBackoffMaxMs : backoff_ms_ * 2ULL);
        backoff_until_ms_ = backend_->now_ms() + backoff_ms_;
    }

    // Mount on the first present (I1): insert directly above the nearest lower mounted layer, else directly
    // below the nearest higher one, so z-order equals enum order regardless of mount order.
    HRESULT mount_slot(CompositionLayer l) noexcept {
        Slot& s = slot(l);
        Target& t = targets_[s.target_idx];
        const uint32_t li = static_cast<uint32_t>(l);
        void* lower = nullptr;
        void* higher = nullptr;
        for (uint32_t j = li; j-- > 0;) {
            const Slot& o = slots_[j];
            if (o.acquired && o.mounted && o.target_idx == s.target_idx) { lower = o.visual; break; }
        }
        if (!lower) {
            for (uint32_t j = li + 1u; j < kCompositionLayerCount; ++j) {
                const Slot& o = slots_[j];
                if (o.acquired && o.mounted && o.target_idx == s.target_idx) { higher = o.visual; break; }
            }
        }
        HRESULT hr;
        if (lower)       hr = backend_->add_visual(t.root, s.visual, TRUE,  lower);
        else if (higher) hr = backend_->add_visual(t.root, s.visual, FALSE, higher);
        else             hr = backend_->add_visual(t.root, s.visual, TRUE,  nullptr);
        if (FAILED(hr)) {
            if (is_device_lost_hr(hr)) on_device_lost();
            return hr;
        }
        hr = backend_->commit();
        ++commits_;
        if (FAILED(hr)) {
            if (is_device_lost_hr(hr)) { on_device_lost(); return hr; }
            backend_->remove_visual(t.root, s.visual);
            return hr;
        }
        s.mounted = true;
        return S_OK;
    }

    void unmount_slot(CompositionLayer l, bool invoke_cb, bool commit_now, bool release_empty_target = false) noexcept {
        Slot& s = slot(l);
        if (!s.acquired) return;
        const uint32_t ti = s.target_idx;
        const HWND hwnd = (ti < kMaxTargets) ? targets_[ti].hwnd : nullptr;
        const RECT place = s.place;
        const InvalidateFn cb = s.cb;
        void* const cb_ctx = s.cb_ctx;
        const bool was_mounted = s.mounted;
        HRESULT    rm_hr = S_OK;
        if (ti < kMaxTargets) {
            Target& t = targets_[ti];
            if (s.mounted && t.root && s.visual) rm_hr = backend_->remove_visual(t.root, s.visual);
            t.layer_mask &= ~composition_layer_bit(l);
        }
        if (s.visual) backend_->release_visual(s.visual);
        const uint32_t next_tok = s.token;
        s = Slot{};
        s.token = next_tok;   // stale leases keep their old token but acquired == false
        if (release_empty_target && ti < kMaxTargets && targets_[ti].target && targets_[ti].layer_mask == 0u) {
            release_target_slot(ti, /*do_commit=*/false);
        }
        if (commit_now) {
            const HRESULT hr = do_commit();
            if (was_mounted && (FAILED(rm_hr) || FAILED(hr)) && !is_device_lost_hr(hr)) drop_everything_after_failed_removal();
        }
        if (invoke_cb && cb && hwnd) cb(cb_ctx, hwnd, place);
    }

    void release_target_slot(uint32_t ti, bool commit_now) noexcept {
        Target& t = targets_[ti];
        if (t.target) ++target_releases_;
        if (t.target) backend_->set_root(t.target, nullptr);
        if (t.root)   backend_->release_visual(t.root);
        if (t.target) backend_->release_target(t.target);
        t = Target{};
        if (commit_now) do_commit();
    }

    void unmount_all_impl(bool invoke_cb, bool commit_now) noexcept {
        for (uint32_t li = kCompositionLayerCount; li-- > 0;) {
            unmount_slot(static_cast<CompositionLayer>(li), invoke_cb, /*do_commit=*/false);
        }
        for (uint32_t ti = 0; ti < kMaxTargets; ++ti) {
            if (targets_[ti].target) release_target_slot(ti, /*do_commit=*/false);
        }
        if (commit_now) do_commit();
    }

    void release_dcomp_device() noexcept {
        if (has_dcomp_device_) backend_->release_device();
        has_dcomp_device_ = false;
        bound_device_key_ = 0ULL;
    }

    // ---- lease entry points ----
    HRESULT lease_present(CompositionLayer l, uint32_t tok) noexcept {
        if (!token_ok(l, tok)) return E_ABORT;
        Slot& s = slot(l);
        if (!s.mounted) {
            const HRESULT hr = mount_slot(l);
            if (FAILED(hr)) return hr;
        }
        Slot& s2 = slot(l);
        if (s2.acquired && s2.has_pending && !s2.handoff) {
            s2.claims = s2.pending;   // P1-8b: grow only after the present that makes the pixels opaque
            s2.has_pending = false;
        }
        return S_OK;
    }
    HRESULT lease_reshape(CompositionLayer l, uint32_t tok, const RECT& place, const RECT* claims, size_t n) noexcept {
        if (!token_ok(l, tok)) return E_ABORT;
        if (comp_rect_empty(place)) return E_INVALIDARG;
        Slot& s = slot(l);
        const RectSet8 want = make_claims(claims, n);
        const bool place_changed = !comp_rect_equal(place, s.place);
        const bool claims_changed = !claims_equal(want, s.has_pending ? s.pending : s.claims);
        if (!place_changed && !claims_changed) return S_OK;   // idempotent
        if (s.handoff) {
            s.saved = intersect_claims(s.saved, want);
        } else {
            s.claims = intersect_claims(s.claims, want);      // P1-8b: shrink before the hole-creating present
        }
        s.pending = want;
        s.has_pending = true;
        if (place_changed) {
            const HRESULT hr = backend_->set_offset(s.visual, static_cast<float>(place.left), static_cast<float>(place.top));
            if (FAILED(hr)) {
                if (is_device_lost_hr(hr)) on_device_lost();
                return hr;                     // s.place keeps the position that is really on screen
            }
            s.place = place;
            if (s.mounted) {
                const HRESULT chr = do_commit();
                if (FAILED(chr)) return chr;   // the caller takes the layer down: it is not where we say it is
            }
        }
        return S_OK;
    }
    void lease_begin_handoff(CompositionLayer l, uint32_t tok) noexcept {
        if (!token_ok(l, tok)) return;
        Slot& s = slot(l);
        s.saved = s.has_pending ? intersect_claims(s.claims, s.pending) : s.claims;
        s.claims.n = 0;
        s.handoff = true;
        s.handoff_start_ms = backend_->now_ms();
    }
    void lease_resume(CompositionLayer l, uint32_t tok) noexcept {
        if (!token_ok(l, tok)) return;
        Slot& s = slot(l);
        s.claims = s.saved;
        s.saved.n = 0;
        s.handoff = false;
        s.handoff_start_ms = 0ULL;
    }
    void lease_finish(CompositionLayer l, uint32_t tok) noexcept {
        if (!token_ok(l, tok)) return;
        backend_->gdi_flush();   // GDI paint queued under the still-mounted visual reaches the surface first
        unmount_slot(l, /*invoke_cb=*/false, /*do_commit=*/true);   // no DwmFlush (P1-12)
    }
    void lease_release(CompositionLayer l, uint32_t tok, bool invoke_cb) noexcept {
        if (!token_ok(l, tok)) return;
        unmount_slot(l, invoke_cb, /*do_commit=*/true);
    }

    ICompositionBackend*  backend_ = nullptr;
    DCompBackend          default_backend_;
    Slot                  slots_[kCompositionLayerCount]{};
    Target                targets_[kMaxTargets]{};
    std::atomic<uint32_t> device_users_{0u};
    std::atomic<uint64_t> device_gen_{1ULL};
    mutable std::atomic<uint64_t> plan_overflows_{0ULL};
    std::atomic<uint64_t> last_any_present_qpc_{0ULL};
    std::atomic<uint64_t> last_layer_present_qpc_[kCompositionLayerCount]{};
    std::atomic<uint64_t> canvas_period_us_{0ULL};
    std::atomic<uint64_t> qpc_freq_{0ULL};
    uint64_t              bound_device_key_ = 0ULL;
    uint64_t              backoff_ms_       = 0ULL;
    uint64_t              backoff_until_ms_ = 0ULL;
    uint64_t              transient_failures_ = 0ULL;
    uint64_t              device_losts_     = 0ULL;
    uint64_t              hard_resets_      = 0ULL;
    uint64_t              commits_          = 0ULL;
    uint64_t              target_creates_   = 0ULL;
    uint64_t              target_releases_  = 0ULL;
    uint32_t              token_counter_    = 0u;
    bool                  has_dcomp_device_ = false;
    bool                  permanently_disabled_ = false;
    bool                  process_detaching_ = false;
};

// ---- VisualLease / HandoffLease out-of-line bodies ----
inline bool VisualLease::valid() const noexcept { return host_ && host_->token_ok(layer_, token_); }
inline bool VisualLease::mounted() const noexcept { return valid() && host_->slot(layer_).mounted; }
inline HWND VisualLease::hwnd() const noexcept { return valid() ? host_->layer_hwnd(layer_) : nullptr; }
inline RectSet8 VisualLease::claims() const noexcept { return valid() ? host_->slot(layer_).claims : RectSet8{}; }
inline HRESULT VisualLease::present() noexcept { return host_ ? host_->lease_present(layer_, token_) : E_ABORT; }
inline HRESULT VisualLease::reshape(const RECT& place, const RECT* claims, size_t n) noexcept {
    return host_ ? host_->lease_reshape(layer_, token_, place, claims, n) : E_ABORT;
}
inline HandoffLease VisualLease::begin_handoff() && noexcept {
    if (!valid()) { host_ = nullptr; return HandoffLease{}; }
    host_->lease_begin_handoff(layer_, token_);
    HandoffLease h{ host_, layer_, token_ };
    host_ = nullptr;
    return h;
}
inline void VisualLease::release() noexcept {
    if (host_) host_->lease_release(layer_, token_, /*invoke_cb=*/false);
    host_ = nullptr;
}
inline void VisualLease::reset() noexcept {
    if (host_) host_->lease_release(layer_, token_, /*invoke_cb=*/true);
    host_ = nullptr;
}

inline bool HandoffLease::valid() const noexcept { return host_ && host_->token_ok(layer_, token_); }
inline VisualLease HandoffLease::resume() && noexcept {
    if (!valid()) { host_ = nullptr; return VisualLease{}; }
    host_->lease_resume(layer_, token_);
    VisualLease v{ host_, layer_, token_ };
    host_ = nullptr;
    return v;
}
inline void HandoffLease::finish() && noexcept {
    if (host_) host_->lease_finish(layer_, token_);
    host_ = nullptr;
}
inline bool HandoffLease::is_watchdog_expired(uint64_t now_ms, uint64_t timeout_ms) const noexcept {
    if (!valid()) return false;
    const uint64_t t0 = host_->slot(layer_).handoff_start_ms;
    return now_ms >= t0 && (now_ms - t0) >= timeout_ms;
}
inline void HandoffLease::teardown() noexcept {
    if (host_) host_->lease_release(layer_, token_, /*invoke_cb=*/true);
    host_ = nullptr;
}

} // namespace csp_turbo
