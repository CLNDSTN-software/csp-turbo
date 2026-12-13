#pragma once

// Engine 82 PR 1C: CspSandbox — the ONLY call boundary from the GPU playback engine into CSP's lazy
// render caches (3D / vector / text / balloon / RenderCache keyframes / keyframed masks).
//
// Verified against CLIPStudioPaint.exe 5.2.1.0 (image base 0x140000000) with dumpbin /DISASM:
//
//   PWLayer::EnsureRendered  0x1425A8260 (RVA 0x25A8260)
//     void __fastcall (BoostSharedPtr* sp_layer, const int32_t* rect4, int32_t lod, int32_t flags)
//     CONSUMES sp_layer: copies it (+1) for the inner 0x1425A8300 call, then releases the CALLER's
//     reference (0x1425A82B2: `mov rbx,[rbx+8]; lock xadd [rbx+8],-1`). CSP call sites (0x14232FAF0,
//     0x142793584) `lock inc` a copy right before the call and never release it afterwards.
//     flags = 0 at the compositor call site 0x14232FB02.
//
//   PWLayer::EnsureMask      0x1425B2DB0 (RVA 0x25B2DB0)
//     void __fastcall (void* renderer, BoostSharedPtr* sp_layer, const int32_t* rect4, int32_t lod)
//     ALSO CONSUMES sp_layer: the epilogue at 0x1425B330A releases [sp+8] exactly like EnsureRendered,
//     and its only caller (0x1425B17E9) `lock inc`s a copy right before the call. (The earlier Gate G2
//     note "borrows" was wrong: borrowing would underflow the layer refcount -> use-after-free.)
//     `renderer` is the `this` of CompositeLayerStackIntoOffscreen (0x1425AC550): rcx is saved to
//     [rbp-50h] and passed unchanged to 0x1425AE920 -> 0x1425B1540 -> EnsureMask (rcx = [rbp+8]).
//     The live renderer therefore latches it from detour_composite_stack and cross-checks it against
//     [CanvasViewRenderer+0x08] before any EnsureMask call.
//
//   0x1434521D0 is NOT a dirty-rect query (design note "GetDirtyRect" was wrong): it is a pure
//   tile-grid snap `out = ((in.x0 >> wsh) << wsh, ..., ((in.x1 - 1 + tw) >> wsh) << wsh, ...)` reading
//   only [off+0xC0/0xC4/0xC8/0xCC]. Logical occupancy therefore uses the per-TileEntry validity that
//   PWOffscreen::IsTileValid (0x143453EE0 -> 0x1434D1980) checks: a tile is clean iff its dirty rect
//   [te+0x18..0x24] is empty AND bit 28 of [te+0x14] is set (allocated OR rendered-empty).
//
// Invariants: I-UI-TOKEN (runtime UI-thread token), I-MAT-CTX (ScopedCspMaterializeOp, never
// ScopedPureUiOverlayOp), I-SEH-LATCH (pre-validate with SEH reads; any fault inside a callee latches
// the sandbox off for the process), I-TEARDOWN (holds no CSP objects: nothing to destroy in DllMain).

#include "gp_engine.hpp" // TileDataSource

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <intrin.h>
#include <span>
#include <vector>

namespace csp_turbo::gp {

// Layout of boost::shared_ptr<T> as CSP passes it: { T* ptr; sp_counted_base* ctrl; }.
// sp_counted_base: [+0] vtable, [+8] use_count (int32), [+0xC] weak_count (int32).
struct CspSpRaw {
    void* ptr  = nullptr;
    void* ctrl = nullptr;
};
static_assert(sizeof(CspSpRaw) == 16u, "boost::shared_ptr is two pointers");

using EnsureRenderedFn = void(__fastcall*)(CspSpRaw* sp_consumed, const int32_t* rect4, int32_t lod, int32_t flags);
using EnsureMaskFn     = void(__fastcall*)(void* renderer, CspSpRaw* sp_consumed, const int32_t* rect4, int32_t lod);

// [layer+0xB8] color render cache / [layer+0xC8] mask mipmap: the slots each callee reads.
static constexpr uint32_t kLayerColorCacheOff = 0xB8u;
static constexpr uint32_t kLayerMaskCacheOff  = 0xC8u;

namespace sandbox_detail {

// SEH-only (no C++ objects): validates a boost::shared_ptr {ptr, ctrl} and the layer slot the callee is
// about to read, then takes ONE extra strong reference with a conditional increment (never revives a
// dying object: use_count <= 0 is refused). The extra reference is the one the callee consumes.
inline bool seh_validate_and_addref(uintptr_t ptr, uintptr_t ctrl, uint32_t probe_off) noexcept {
    if (ptr == 0u || ctrl == 0u) return false;
    __try {
        if (*reinterpret_cast<void* const*>(ctrl) == nullptr) return false;          // vtable
        if (*reinterpret_cast<void* const*>(ptr) == nullptr) return false;           // PWLayer vtable
        if (*reinterpret_cast<void* const*>(ptr + probe_off) == nullptr) return false; // cache slot present
        auto* uc = reinterpret_cast<volatile long*>(ctrl + 8u);
        auto* wc = reinterpret_cast<volatile long*>(ctrl + 12u);
        long cur = *uc;
        for (int i = 0; i < 64; ++i) {
            if (cur <= 0 || cur > (1L << 24) || *wc < 1) return false;
            const long prev = _InterlockedCompareExchange(uc, cur + 1, cur);
            if (prev == cur) return true;
            cur = prev;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline long seh_read_use_count(uintptr_t ctrl) noexcept {
    if (ctrl == 0u) return -1;
    __try {
        return *reinterpret_cast<const volatile long*>(ctrl + 8u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

inline bool seh_call_ensure_rendered(EnsureRenderedFn fn, CspSpRaw* sp, const int32_t* rect4, int32_t lod, uint32_t& out_code) noexcept {
    out_code = 0u;
    __try {
        fn(sp, rect4, lod, 0);
        return true;
    } __except (out_code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool seh_call_ensure_mask(EnsureMaskFn fn, void* renderer, CspSpRaw* sp, const int32_t* rect4, int32_t lod, uint32_t& out_code) noexcept {
    out_code = 0u;
    __try {
        fn(renderer, sp, rect4, lod);
        return true;
    } __except (out_code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace sandbox_detail

// A fresh, ref-incremented copy of a layer's boost::shared_ptr for a callee that CONSUMES its argument.
// `make()` validates with SEH reads BEFORE the locking callee runs; once handed to the callee the copy
// is owned by CSP (never released here).
class ConsumedSp {
public:
    static bool make(uintptr_t ptr, uintptr_t ctrl, uint32_t probe_off, ConsumedSp& out) noexcept {
        out.sp_ = CspSpRaw{};
        if (!sandbox_detail::seh_validate_and_addref(ptr, ctrl, probe_off)) return false;
        out.sp_.ptr  = reinterpret_cast<void*>(ptr);
        out.sp_.ctrl = reinterpret_cast<void*>(ctrl);
        return true;
    }
    CspSpRaw* hand_over() noexcept { return &sp_; }
private:
    CspSpRaw sp_{};
};

// Hooks the live DLL installs (dllmain.cpp): enter = ++t_in_composite_or_3d and TLS
// bypass_composite_cache = true; leave restores both. Real tile-write hooks and tile_write_seq stay
// live (this is NOT ScopedPureUiOverlayOp), so every tile CSP rewrites bumps its epoch normally.
struct MatCtxHooks {
    void (*enter)() noexcept = nullptr;
    void (*leave)() noexcept = nullptr;
};

class ScopedCspMaterializeOp {
public:
    explicit ScopedCspMaterializeOp(const MatCtxHooks& h) noexcept : h_(h) { if (h_.enter) h_.enter(); }
    ~ScopedCspMaterializeOp() noexcept { if (h_.leave) h_.leave(); }
    ScopedCspMaterializeOp(const ScopedCspMaterializeOp&)            = delete;
    ScopedCspMaterializeOp& operator=(const ScopedCspMaterializeOp&) = delete;
private:
    MatCtxHooks h_{};
};

class CspSandbox {
public:
    enum class Status : uint8_t { Ok = 0u, Refused = 1u, Faulted = 2u };
    using LogFn = void (*)(const char* msg) noexcept;

    void bind(EnsureRenderedFn er, EnsureMaskFn em, MatCtxHooks hooks, LogFn log = nullptr) noexcept {
        fn_er_ = er;
        fn_em_ = em;
        hooks_ = hooks;
        log_   = log;
    }
    bool can_render() const noexcept { return fn_er_ != nullptr && !tripped(); }
    bool can_mask()   const noexcept { return fn_em_ != nullptr && !tripped(); }

    // I-SEH-LATCH: process-wide (per loaded DLL generation) latch. Once set, every Rung::Lazy feature is
    // Stock (FeaturePolicy::lazy_disabled) and no CSP callee is ever invoked again.
    static bool tripped() noexcept { return s_tripped_.load(std::memory_order_acquire); }
    static void debug_reset_trip_for_tests() noexcept { s_tripped_.store(false, std::memory_order_release); }

    Status ensure_rendered(const UiThreadToken& ui, uintptr_t layer, uintptr_t ctrl, const int32_t rect4[4], int32_t lod) noexcept {
        if (!pre_call_ok(ui, fn_er_, rect4, lod)) return refuse();
        ConsumedSp sp{};
        if (!ConsumedSp::make(layer, ctrl, kLayerColorCacheOff, sp)) return refuse();
        uint32_t code = 0u;
        bool ok = false;
        {
            ScopedCspMaterializeOp ctx(hooks_); // I-MAT-CTX
            ok = sandbox_detail::seh_call_ensure_rendered(fn_er_, sp.hand_over(), rect4, lod, code);
        }
        ++calls_;
        if (!ok) return trip("EnsureRendered", code);
        return Status::Ok;
    }

    Status ensure_mask(const UiThreadToken& ui, void* renderer, uintptr_t layer, uintptr_t ctrl, const int32_t rect4[4], int32_t lod) noexcept {
        if (!pre_call_ok(ui, fn_em_, rect4, lod) || renderer == nullptr) return refuse();
        ConsumedSp sp{};
        if (!ConsumedSp::make(layer, ctrl, kLayerMaskCacheOff, sp)) return refuse();
        uint32_t code = 0u;
        bool ok = false;
        {
            ScopedCspMaterializeOp ctx(hooks_); // I-MAT-CTX
            ok = sandbox_detail::seh_call_ensure_mask(fn_em_, renderer, sp.hand_over(), rect4, lod, code);
        }
        ++calls_;
        if (!ok) return trip("EnsureMask", code);
        return Status::Ok;
    }

    uint64_t calls()    const noexcept { return calls_; }
    uint64_t refusals() const noexcept { return refusals_; }
    uint32_t last_fault_code() const noexcept { return last_fault_code_; }

private:
    template <typename Fn>
    static bool pre_call_ok(const UiThreadToken& ui, Fn fn, const int32_t rect4[4], int32_t lod) noexcept {
        if (fn == nullptr || tripped()) return false;
        // I-UI-TOKEN: the token was minted on the UI thread; re-check we are still on it.
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return false;
        if (!rect4 || rect4[2] <= rect4[0] || rect4[3] <= rect4[1]) return false;
        return lod >= 0 && lod <= static_cast<int32_t>(kMaxLod);
    }
    Status refuse() noexcept { ++refusals_; return Status::Refused; }
    Status trip(const char* what, uint32_t code) noexcept {
        last_fault_code_ = code;
        s_tripped_.store(true, std::memory_order_release);
        if (log_) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "[E82] CspSandbox: SEH fault 0x%08X inside %s -> sandbox latched OFF (Lazy features -> Stock)",
                          static_cast<unsigned>(code), what);
            log_(buf);
        }
        return Status::Faulted;
    }

    inline static std::atomic<bool> s_tripped_{false};
    EnsureRenderedFn fn_er_ = nullptr;
    EnsureMaskFn     fn_em_ = nullptr;
    MatCtxHooks      hooks_{};
    LogFn            log_   = nullptr;
    uint64_t         calls_    = 0u;
    uint64_t         refusals_ = 0u;
    uint32_t         last_fault_code_ = 0u;
};

// ============================================================================
// Pure planning helpers (UI thread, zero CSP calls)
// ============================================================================

// Surface-local tile rect of surface `sd` (canvas origin lazy_ox/oy at Level 0) covered by `win`.
inline bool lazy_surface_tile_rect(const SurfaceDesc& sd, const ViewWindow& win,
                                   int32_t& tx0, int32_t& ty0, int32_t& tx1, int32_t& ty1) noexcept {
    const uint8_t lod = win.lod.k;
    if (sd.num_levels == 0u || !sd.levels[0].valid || win.empty()) return false;
    const int32_t ox = floor_div_pow2(sd.lazy_ox, lod);
    const int32_t oy = floor_div_pow2(sd.lazy_oy, lod);
    const int32_t ltx = std::max<int32_t>(1, (sd.levels[0].tiles_x + (1 << lod) - 1) >> lod);
    const int32_t lty = std::max<int32_t>(1, (sd.levels[0].tiles_y + (1 << lod) - 1) >> lod);
    const int32_t px0 = static_cast<int32_t>(win.t0.x) * kTileSize - ox;
    const int32_t py0 = static_cast<int32_t>(win.t0.y) * kTileSize - oy;
    const int32_t px1 = static_cast<int32_t>(win.t1.x) * kTileSize - ox;
    const int32_t py1 = static_cast<int32_t>(win.t1.y) * kTileSize - oy;
    tx0 = std::clamp<int32_t>(floor_div_pow2(px0, 8u), 0, ltx);
    ty0 = std::clamp<int32_t>(floor_div_pow2(py0, 8u), 0, lty);
    tx1 = std::clamp<int32_t>(floor_div_pow2(px1 + kTileSize - 1, 8u), tx0, ltx);
    ty1 = std::clamp<int32_t>(floor_div_pow2(py1 + kTileSize - 1, 8u), ty0, lty);
    return tx1 > tx0 && ty1 > ty0;
}

// I-LAZY-OCC: every Stale tile of every CspLazy surface inside the visible window (logical occupancy
// is consulted first, so unrasterized tiles are never culled before tile_state()). Census scenes are
// never materialized (I-CENSUS-PURE).
inline void collect_lazy_reqs(const FrameScene& scene, const SurfaceTable& surfaces, const ViewWindow& win,
                              const TileDataSource& src, std::vector<MaterializeReq>& out) {
    out.clear();
    if (scene.census) return;
    auto scan = [&](SurfaceId sid) {
        const SurfaceDesc* sd = surfaces.get(sid);
        if (!sd || !sd->is_lazy()) return;
        int32_t tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
        if (!lazy_surface_tile_rect(*sd, win, tx0, ty0, tx1, ty1)) return;
        for (int32_t ty = ty0; ty < ty1; ++ty) {
            for (int32_t tx = tx0; tx < tx1; ++tx) {
                if (!sd->tile_occupied_at_lod(win.lod.k, tx, ty)) continue;
                const TileXY t{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                if (src.tile_state(*sd, win.lod, t) == TileState::Stale) out.push_back(MaterializeReq{ sid, win.lod, t });
            }
        }
    };
    for (const LazyLayerRef& lz : scene.lazy) {
        scan(lz.color);
        if (lz.mask.valid()) scan(lz.mask);
    }
}

// One coalesced CSP call per (surface, LOD): the bounding tile rect of its Stale requests.
struct MatBatch {
    SurfaceId sid{};
    Lod       lod{ 0u };
    int32_t   tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0; // exclusive
    uint32_t  tiles = 0u;
};

inline void coalesce_mat_reqs(std::span<const MaterializeReq> reqs, std::vector<MatBatch>& out) {
    out.clear();
    for (const MaterializeReq& r : reqs) {
        auto it = std::find_if(out.begin(), out.end(), [&](const MatBatch& b) { return b.sid == r.sid && b.lod == r.lod; });
        if (it == out.end()) {
            MatBatch b{};
            b.sid = r.sid; b.lod = r.lod;
            b.tx0 = r.tile.x; b.ty0 = r.tile.y; b.tx1 = r.tile.x + 1; b.ty1 = r.tile.y + 1;
            b.tiles = 1u;
            out.push_back(b);
        } else {
            it->tx0 = std::min<int32_t>(it->tx0, r.tile.x);
            it->ty0 = std::min<int32_t>(it->ty0, r.tile.y);
            it->tx1 = std::max<int32_t>(it->tx1, r.tile.x + 1);
            it->ty1 = std::max<int32_t>(it->ty1, r.tile.y + 1);
            ++it->tiles;
        }
    }
}

// Canvas-space rect at `lod` (what EnsureRendered / EnsureMask take) of a surface-local tile rect.
// CSP scales layer offsets by round-half-away (EnsureMask 0x1425B2E84..); we map with floor, so the
// rect is padded by 2 px to cover the <= 1 px rounding difference, then clamped to the canvas at `lod`.
inline bool mat_batch_canvas_rect(const SurfaceDesc& sd, const MatBatch& b, int32_t canvas_w, int32_t canvas_h,
                                  int32_t out_rect[4]) noexcept {
    const uint8_t lod = b.lod.k;
    const int32_t ox = floor_div_pow2(sd.lazy_ox, lod);
    const int32_t oy = floor_div_pow2(sd.lazy_oy, lod);
    const int32_t cw = std::max<int32_t>(1, (canvas_w + (1 << lod) - 1) >> lod);
    const int32_t ch = std::max<int32_t>(1, (canvas_h + (1 << lod) - 1) >> lod);
    out_rect[0] = std::clamp<int32_t>(b.tx0 * kTileSize + ox - 2, 0, cw);
    out_rect[1] = std::clamp<int32_t>(b.ty0 * kTileSize + oy - 2, 0, ch);
    out_rect[2] = std::clamp<int32_t>(b.tx1 * kTileSize + ox + 2, 0, cw);
    out_rect[3] = std::clamp<int32_t>(b.ty1 * kTileSize + oy + 2, 0, ch);
    return out_rect[2] > out_rect[0] && out_rect[3] > out_rect[1];
}

// Coalesced, budgeted UI-thread materialization (I-UI-ORDER). At least one batch always runs for the
// current paint; later batches past `budget_us` are deferred (Stale -> retried next frame).
template <typename NowUsFn>
MaterializeResult run_lazy_materialize(
    const UiThreadToken&            ui,
    const FrameScene&               scene,
    const SurfaceTable&             surfaces,
    std::span<const MaterializeReq> reqs,
    CspSandbox&                     sandbox,
    void*                           mask_renderer,
    uint32_t                        budget_us,
    NowUsFn&&                       now_us
) noexcept {
    MaterializeResult res{};
    if (reqs.empty()) return res;
    if (scene.census || CspSandbox::tripped() || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) {
        res.refused        = true;
        res.ok             = false;
        res.tiles_deferred = static_cast<uint32_t>(reqs.size());
        return res;
    }
    std::vector<MatBatch> batches;
    coalesce_mat_reqs(reqs, batches);
    const uint64_t t0 = now_us();
    uint32_t batches_run = 0u;
    for (const MatBatch& b : batches) {
        const SurfaceDesc* sd = surfaces.get(b.sid);
        const bool over = batches_run > 0u && (now_us() - t0) >= budget_us;
        int32_t rect[4]{};
        if (over || !sd || !sd->is_lazy() || sd->layer_ptr == 0u ||
            !mat_batch_canvas_rect(*sd, b, scene.canvas_w, scene.canvas_h, rect)) {
            res.tiles_deferred += b.tiles;
            continue;
        }
        const CspSandbox::Status st = sd->is_mask
            ? sandbox.ensure_mask(ui, mask_renderer, sd->layer_ptr, sd->layer_ctrl, rect, b.lod.k)
            : sandbox.ensure_rendered(ui, sd->layer_ptr, sd->layer_ctrl, rect, b.lod.k);
        ++batches_run;
        if (st == CspSandbox::Status::Faulted) {
            ++res.calls;
            res.faulted = true;
            res.ok      = false;
            res.tiles_deferred += b.tiles;
            break;
        }
        if (st == CspSandbox::Status::Refused) {
            res.tiles_deferred += b.tiles;
            continue;
        }
        ++res.calls;
        res.tiles_done += b.tiles;
        res.touched.push_back(MaterializeResult::Touched{ b.sid, sd->stable_key, b.lod, b.tx0, b.ty0, b.tx1, b.ty1 });
    }
    // Everything not materialized (budget, refusal, fault) stays Stale and is retried next frame.
    res.tiles_deferred = static_cast<uint32_t>(reqs.size()) - std::min<uint32_t>(res.tiles_done, static_cast<uint32_t>(reqs.size()));
    const uint64_t el = now_us() - t0;
    res.elapsed_us = static_cast<uint32_t>(std::min<uint64_t>(el, 0xFFFFFFFFULL));
    return res;
}

} // namespace csp_turbo::gp
