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
#include <type_traits>
#include <unordered_map>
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

// ============================================================================
// PR 2A: tonal-correction probe bindings (Gate G4, CLIPStudioPaint.exe 5.2.1.0)
// ============================================================================
//
//   Correction::Cb20          0x1424B6580  PropID 0x21 kind 0x0D cb20: picks the layer's render level from
//                                          arg10 (mip chain at the zoom), reads PropID 0x2BC and calls
//   Correction::RenderTarget  0x1424B6370  void (CspSpRaw* spec_consumed, PWOffscreen* target, const int32_t
//                                          rect4[4], TileAcc* src_acc): for every tile of rect it locks target
//                                          (write) + GetOffscreen(src_acc) (read) and runs the 0x2BC boost::function
//                                          span kernel (0x142610730), then MarkTilesValid. CONSUMES spec (every path
//                                          ends in SharedPtr::Dtor / an explicit release). Requires src_acc's locked
//                                          rect (0x142E09240: [acc+0x18]) to lie inside rect4. Touches nothing but
//                                          `target` and `src_acc`'s offscreen: no layer / document side effects.
//   PWLayer::GetPropCorrection 0x1424B2AC0 int (PWLayer*, int32_t prop, CspSpRaw* out): typed PropID 0x2BC
//                                          getter (boost::any typeid 0x145C0A048); out gets +1 (caller releases).
//   PWLayer::GetPropInt       0x1423BF300  PropID 0x21 kind reader used by 0x1423DB520.
//
// The probe runs CSP's own correction kernel on a per-session 256 x kCorrProbeMaxRows scratch pair
// (src / target PWOffscreen, PWOffscreen::Create + InitRgba exactly like the verified palette-icon path),
// so the LUT is baked from CSP's math, never re-implemented. Scratch objects are created lazily on the UI
// thread and released only by release_scratch() on the UI thread (Idle / DisableOrStockMode): DllMain never
// calls into CSP (I-TEARDOWN).
struct CorrectionProbeFns {
    using GetCorrSpFn   = int32_t(__fastcall*)(void* layer, int32_t prop_id, CspSpRaw* out_sp);
    using CorrRenderFn  = void(__fastcall*)(CspSpRaw* spec_consumed, void* target_off, const int32_t* rect4, void* src_acc);
    using OffCreateFn   = CspSpRaw*(__fastcall*)(CspSpRaw* out_sp);
    using OffInitRgbaFn = void(__fastcall*)(void* off, int32_t w, int32_t h, int32_t bpc_bytes);
    using AccCtorFn     = void*(__fastcall*)(void* acc, void* off);
    using AccLockFn     = int32_t(__fastcall*)(void* acc, int32_t write_mode, const int32_t rect4[4]);
    using AccSeekFn     = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);
    using Void1Fn       = void(__fastcall*)(void*);

    GetCorrSpFn   get_corr_sp   = nullptr;
    CorrRenderFn  corr_render   = nullptr;
    OffCreateFn   off_create    = nullptr;
    OffInitRgbaFn off_init_rgba = nullptr;
    AccCtorFn     acc_ctor      = nullptr;
    AccLockFn     acc_lock      = nullptr;
    AccSeekFn     acc_seek      = nullptr;
    Void1Fn       acc_dtor      = nullptr;
    Void1Fn       sp_dtor       = nullptr;

    bool ok() const noexcept {
        return get_corr_sp && corr_render && off_create && off_init_rgba && acc_ctor && acc_lock && acc_seek &&
               acc_dtor && sp_dtor;
    }
};

// PR 2B (Gate G5 §1): CSP's own color-proof converter. IsReady (0x141BAEE00) lazily Builds the converter
// (UI thread only, not thread-safe); Convert (0x141BAEE30) maps straight 8-bit R, G, B in place (alpha is
// never read). Both take the PWColorTranslation* ([PWRender+0x68]) in rcx.
struct ProofProbeFns {
    using IsReadyFn = int32_t(__fastcall*)(void* conv);
    using ConvertFn = int32_t(__fastcall*)(void* conv, uint8_t* r, uint8_t* g, uint8_t* b);
    using Void1Fn   = void(__fastcall*)(void*);
    IsReadyFn is_ready = nullptr;
    ConvertFn convert  = nullptr;
    Void1Fn   sp_dtor  = nullptr;
    bool ok() const noexcept { return is_ready && convert && sp_dtor; }
};
static constexpr uint32_t kProofProbeMaxPx = 8192u;

// PR 3A (Gate G5 §2a, C5): PWOffscreen tile-storage release helpers. PWOffscreen::ClearRect (0x14345EF40)
// only memsets allocated tiles and never frees a slab; these are the calls that actually drop storage.
//   ReleaseTile      0x1434518D0  void (PWOffscreen*, int tile_idx): no-op while another thread's rect lock
//                                 overlaps the tile; else TileEntry::Release (unlock, reset [te+0x38], Notify).
//   ReleaseAllTiles  0x143451A80  void (PWOffscreen*): no-op while ANY TileAcc rect lock is live (+0x118 != +0x120).
//   GetTileIdx       0x1434522A0  int (PWOffscreen*, int x, int y)  pixel coords -> tile index.
//   IsTileAllocated  0x143454000  int (PWOffscreen*, int x, int y)  [te+0x38] != 0.
// Bound for the future ProxyCb20 / ProxyFx scratch cleanup. CspSandbox only ever releases tiles of
// offscreens IT owns (its private scratch): CSP layer caches are never released (undo COW snapshots share
// tile storage by refcount, and the lazy rung relies on CSP's own tile validity).
struct TileReleaseFns {
    using ReleaseTileFn     = void(__fastcall*)(void* off, int32_t tile_idx);
    using ReleaseAllTilesFn = void(__fastcall*)(void* off);
    using GetTileIdxFn      = int32_t(__fastcall*)(void* off, int32_t x, int32_t y);
    using IsTileAllocFn     = int32_t(__fastcall*)(void* off, int32_t x, int32_t y);
    ReleaseTileFn     release_tile      = nullptr;
    ReleaseAllTilesFn release_all_tiles = nullptr;
    GetTileIdxFn      get_tile_idx      = nullptr;
    IsTileAllocFn     is_tile_allocated = nullptr;
    bool ok() const noexcept { return release_tile && release_all_tiles && get_tile_idx && is_tile_allocated; }
};

static constexpr int32_t  kPropCorrection   = 0x2BC;
static constexpr int32_t  kCb20KindTonal    = 0x0D;
static constexpr uint32_t kCorrProbeMaxRows = 32u;   // >= LutBaker::kFullRows
// TileAcc after LockRect + Seek(0, 0) (verified: csp_native_palette_host.hpp build_icon_offscreen_seh).
static constexpr uint32_t kAccAlphaPtrOff    = 0x58u;
static constexpr uint32_t kAccRgbPtrOff      = 0x60u;
static constexpr uint32_t kAccRgbStrideOff   = 0x98u;
static constexpr uint32_t kAccAlphaStrideOff = 0xA0u;
static constexpr size_t   kAccBytes          = 0x200u; // >= 0x140 (stack stride of two accs at 0x1424B6370)
// PWOffscreen tile size (InitRgba): [+0xC0] tile width, [+0xC4] tile height.
static constexpr uint32_t kOffTileWOff = 0xC0u;
static constexpr uint32_t kOffTileHOff = 0xC4u;

namespace sandbox_detail {

enum : int { kProbeOk = 0, kProbeRefused = 1, kProbeFaulted = 2 };

inline int seh_create_scratch(const CorrectionProbeFns& f, CspSpRaw& sp, int32_t w, int32_t h, uint32_t& code) noexcept {
    code = 0u;
    __try {
        f.off_create(&sp);
        if (!sp.ptr) return kProbeRefused;
        f.off_init_rgba(sp.ptr, w, h, 1);
        const int32_t tw = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(sp.ptr) + kOffTileWOff);
        const int32_t th = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(sp.ptr) + kOffTileHOff);
        return (tw >= w && th >= h) ? kProbeOk : kProbeRefused; // whole probe strip inside tile (0, 0)
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}

inline int seh_release_sp(const CorrectionProbeFns& f, CspSpRaw& sp, uint32_t& code) noexcept {
    code = 0u;
    if (!sp.ptr && !sp.ctrl) return kProbeOk;
    __try {
        f.sp_dtor(&sp);
        sp = CspSpRaw{};
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        sp = CspSpRaw{};
        return kProbeFaulted;
    }
}

// One probe run (all CSP calls under one SEH frame; POD locals only).
inline int seh_probe_run(const CorrectionProbeFns& f, void* layer, void* src_off, void* dst_off,
                         const uint32_t* in, uint32_t* out, uint32_t rows, uint32_t fill, uint32_t& code) noexcept {
    code = 0u;
    __try {
        const int32_t rect[4] = { 0, 0, static_cast<int32_t>(kProbeRowPx), static_cast<int32_t>(rows) };
        alignas(16) uint8_t acc[kAccBytes];
        // 1. Source strip: straight BGRA probe pixels (BGRx plane + separate alpha plane).
        std::memset(acc, 0, sizeof(acc));
        f.acc_ctor(acc, src_off);
        bool wrote = false;
        if (f.acc_lock(acc, 1, rect) != 0 && f.acc_seek(acc, 0, 0) != 0) {
            uint8_t* rgb = *reinterpret_cast<uint8_t* const*>(acc + kAccRgbPtrOff);
            uint8_t* alp = *reinterpret_cast<uint8_t* const*>(acc + kAccAlphaPtrOff);
            const int32_t rs = *reinterpret_cast<const int32_t*>(acc + kAccRgbStrideOff);
            const int32_t as = *reinterpret_cast<const int32_t*>(acc + kAccAlphaStrideOff);
            if (rgb && alp && rs >= static_cast<int32_t>(kProbeRowPx * 4u) && as >= static_cast<int32_t>(kProbeRowPx)) {
                for (uint32_t y = 0u; y < rows; ++y) {
                    uint8_t* rr = rgb + static_cast<size_t>(y) * static_cast<size_t>(rs);
                    uint8_t* ar = alp + static_cast<size_t>(y) * static_cast<size_t>(as);
                    for (uint32_t x = 0u; x < kProbeRowPx; ++x) {
                        const uint32_t p = in[y * kProbeRowPx + x];
                        rr[x * 4u + 0u] = static_cast<uint8_t>(p);
                        rr[x * 4u + 1u] = static_cast<uint8_t>(p >> 8);
                        rr[x * 4u + 2u] = static_cast<uint8_t>(p >> 16);
                        rr[x * 4u + 3u] = 0xFFu;
                        ar[x] = static_cast<uint8_t>(p >> 24);
                    }
                }
                wrote = true;
            }
        }
        f.acc_dtor(acc);
        if (!wrote) return kProbeRefused;
        // 2. Target strip: known fill (a kernel that writes nothing is detected by LutBaker::bake).
        std::memset(acc, 0, sizeof(acc));
        f.acc_ctor(acc, dst_off);
        wrote = false;
        if (f.acc_lock(acc, 1, rect) != 0 && f.acc_seek(acc, 0, 0) != 0) {
            uint8_t* rgb = *reinterpret_cast<uint8_t* const*>(acc + kAccRgbPtrOff);
            const int32_t rs = *reinterpret_cast<const int32_t*>(acc + kAccRgbStrideOff);
            if (rgb && rs >= static_cast<int32_t>(kProbeRowPx * 4u)) {
                for (uint32_t y = 0u; y < rows; ++y) {
                    uint8_t* rr = rgb + static_cast<size_t>(y) * static_cast<size_t>(rs);
                    for (uint32_t x = 0u; x < kProbeRowPx; ++x) {
                        rr[x * 4u + 0u] = static_cast<uint8_t>(fill);
                        rr[x * 4u + 1u] = static_cast<uint8_t>(fill >> 8);
                        rr[x * 4u + 2u] = static_cast<uint8_t>(fill >> 16);
                        rr[x * 4u + 3u] = 0xFFu;
                    }
                }
                wrote = true;
            }
        }
        f.acc_dtor(acc);
        if (!wrote) return kProbeRefused;
        // 3. CSP's correction kernel: target = correction(src) over rect.
        CspSpRaw spec{};
        if (f.get_corr_sp(layer, kPropCorrection, &spec) == 0 || spec.ptr == nullptr) {
            if (spec.ctrl) f.sp_dtor(&spec);
            return kProbeRefused;
        }
        std::memset(acc, 0, sizeof(acc));
        f.acc_ctor(acc, src_off);
        if (f.acc_lock(acc, 0, rect) == 0) {
            f.acc_dtor(acc);
            f.sp_dtor(&spec);
            return kProbeRefused;
        }
        f.corr_render(&spec, dst_off, rect, acc); // consumes spec
        f.acc_dtor(acc);
        // 4. Read back the corrected RGB.
        std::memset(acc, 0, sizeof(acc));
        f.acc_ctor(acc, dst_off);
        bool read = false;
        if (f.acc_lock(acc, 0, rect) != 0 && f.acc_seek(acc, 0, 0) != 0) {
            const uint8_t* rgb = *reinterpret_cast<const uint8_t* const*>(acc + kAccRgbPtrOff);
            const int32_t rs = *reinterpret_cast<const int32_t*>(acc + kAccRgbStrideOff);
            if (rgb && rs >= static_cast<int32_t>(kProbeRowPx * 4u)) {
                for (uint32_t y = 0u; y < rows; ++y) {
                    const uint8_t* rr = rgb + static_cast<size_t>(y) * static_cast<size_t>(rs);
                    for (uint32_t x = 0u; x < kProbeRowPx; ++x) {
                        out[y * kProbeRowPx + x] = 0xFF000000u | static_cast<uint32_t>(rr[x * 4u + 0u]) |
                                                   (static_cast<uint32_t>(rr[x * 4u + 1u]) << 8) |
                                                   (static_cast<uint32_t>(rr[x * 4u + 2u]) << 16);
                    }
                }
                read = true;
            }
        }
        f.acc_dtor(acc);
        return read ? kProbeOk : kProbeRefused;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}

// PR 2B: IsReady (Build if needed) once, then Convert per pixel (in place, straight RGB). Convert's return
// value is not relied on (its hit / miss paths are not verified); IsReady == 0 -> refused.
inline int seh_proof_run(const ProofProbeFns& f, void* conv, const uint32_t* in, uint32_t* out, uint32_t n, uint32_t& code) noexcept {
    code = 0u;
    __try {
        if (f.is_ready(conv) == 0) return kProbeRefused;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t p = in[i];
            uint8_t b = static_cast<uint8_t>(p), g = static_cast<uint8_t>(p >> 8), r = static_cast<uint8_t>(p >> 16);
            (void)f.convert(conv, &r, &g, &b);
            out[i] = 0xFF000000u | static_cast<uint32_t>(b) | (static_cast<uint32_t>(g) << 8) | (static_cast<uint32_t>(r) << 16);
        }
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}

inline int seh_release_raw_sp(ProofProbeFns::Void1Fn dtor, CspSpRaw& sp, uint32_t& code) noexcept {
    code = 0u;
    __try {
        dtor(&sp);
        sp = CspSpRaw{};
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        sp = CspSpRaw{};
        return kProbeFaulted;
    }
}

// PR 3A: SEH wrappers over the PWOffscreen tile-release helpers (kProbeOk / kProbeFaulted).
inline int seh_tile_release(const TileReleaseFns& f, void* off, int32_t x, int32_t y, uint32_t& code) noexcept {
    code = 0u;
    __try {
        const int32_t idx = f.get_tile_idx(off, x, y);
        if (idx < 0) return kProbeRefused;
        f.release_tile(off, idx);
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}
inline int seh_tile_release_all(const TileReleaseFns& f, void* off, uint32_t& code) noexcept {
    code = 0u;
    __try {
        f.release_all_tiles(off);
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}
inline int seh_tile_is_allocated(const TileReleaseFns& f, void* off, int32_t x, int32_t y, int32_t& out, uint32_t& code) noexcept {
    code = 0u; out = 0;
    __try {
        out = f.is_tile_allocated(off, x, y);
        return kProbeOk;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return kProbeFaulted;
    }
}

inline bool seh_layer_alive(uintptr_t layer, uintptr_t ctrl) noexcept {
    if (layer == 0u || ctrl == 0u) return false;
    __try {
        if (*reinterpret_cast<void* const*>(layer) == nullptr) return false;
        if (*reinterpret_cast<void* const*>(ctrl) == nullptr) return false;
        const long uc = *reinterpret_cast<const volatile long*>(ctrl + 8u);
        return uc > 0 && uc <= (1L << 24);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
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

    // ---------------- PR 2A: correction-kernel probe ----------------
    void bind_probe(const CorrectionProbeFns& f) noexcept { probe_ = f; }
    bool can_probe() const noexcept { return probe_.ok() && !tripped(); }
    bool has_scratch() const noexcept { return scratch_src_.ptr != nullptr || scratch_dst_.ptr != nullptr; }
    uint64_t probes() const noexcept { return probes_; }

    // Runs `layer`'s PropID 0x2BC correction kernel on `n` probe pixels (rows of kProbeRowPx). UI thread only
    // (UiThreadToken), between wait_preplan_done() and the next kick_async_preplan() (I-UI-ORDER), inside
    // ScopedCspMaterializeOp (I-MAT-CTX). Any SEH fault latches the sandbox off (I-SEH-LATCH).
    Status probe_cb20(const UiThreadToken& ui, uintptr_t layer, uintptr_t ctrl,
                      const uint32_t* in, uint32_t* out, uint32_t n, uint32_t target_fill) noexcept {
        if (!probe_.ok() || tripped() || !in || !out) return refuse();
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return refuse();
        if (n == 0u || (n % kProbeRowPx) != 0u || n / kProbeRowPx > kCorrProbeMaxRows) return refuse();
        if (!sandbox_detail::seh_layer_alive(layer, ctrl)) return refuse();
        uint32_t code = 0u;
        if (!has_scratch()) {
            const int32_t w = static_cast<int32_t>(kProbeRowPx), h = static_cast<int32_t>(kCorrProbeMaxRows);
            int st = sandbox_detail::seh_create_scratch(probe_, scratch_src_, w, h, code);
            if (st == sandbox_detail::kProbeOk) st = sandbox_detail::seh_create_scratch(probe_, scratch_dst_, w, h, code);
            if (st == sandbox_detail::kProbeFaulted) return trip("PWOffscreen::Create/InitRgba (probe scratch)", code);
            if (st != sandbox_detail::kProbeOk) { release_scratch(ui); return refuse(); }
        }
        int st = sandbox_detail::kProbeRefused;
        {
            ScopedCspMaterializeOp ctx(hooks_); // I-MAT-CTX
            st = sandbox_detail::seh_probe_run(probe_, reinterpret_cast<void*>(layer), scratch_src_.ptr, scratch_dst_.ptr,
                                               in, out, n / kProbeRowPx, target_fill, code);
        }
        ++probes_;
        if (st == sandbox_detail::kProbeFaulted) return trip("Correction::RenderTarget (probe_cb20)", code);
        if (st != sandbox_detail::kProbeOk) return refuse();
        return Status::Ok;
    }

    // ---------------- PR 2B: color-proof converter probe ----------------
    void bind_proof(const ProofProbeFns& f) noexcept { proof_ = f; }
    bool can_proof() const noexcept { return proof_.ok() && !tripped(); }
    uint64_t proof_probes() const noexcept { return proof_probes_; }

    // Runs CSP's PWColorTranslation::IsReady + Convert on `n` straight pixels (out = converted RGB, a = 255).
    // UI thread only (UiThreadToken), never while CSP's render fn runs (we are inside the Paint detour, before
    // the original). Holds a ref on the converter's control block ([PWRender+0x70]) for the call; any SEH
    // fault latches the sandbox off (I-SEH-LATCH).
    Status proof_convert(const UiThreadToken& ui, uintptr_t conv, uintptr_t ctrl,
                         const uint32_t* in, uint32_t* out, uint32_t n) noexcept {
        if (!proof_.ok() || tripped() || !in || !out || n == 0u || n > kProofProbeMaxPx) return refuse();
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return refuse();
        ConsumedSp sp{};
        if (!ConsumedSp::make(conv, ctrl, 0u, sp)) return refuse();
        uint32_t code = 0u;
        const int st = sandbox_detail::seh_proof_run(proof_, reinterpret_cast<void*>(conv), in, out, n, code);
        uint32_t rcode = 0u;
        const int rst = sandbox_detail::seh_release_raw_sp(proof_.sp_dtor, *sp.hand_over(), rcode);
        ++proof_probes_;
        if (st == sandbox_detail::kProbeFaulted) return trip("PWColorTranslation::IsReady/Convert (proof)", code);
        if (rst == sandbox_detail::kProbeFaulted) return trip("SharedPtr::Dtor (proof converter ref)", rcode);
        if (st != sandbox_detail::kProbeOk) return refuse();
        return Status::Ok;
    }

    // ---------------- PR 3A: PWOffscreen tile release (sandbox-owned scratch only) ----------------
    void bind_tile_release(const TileReleaseFns& f) noexcept { tiles_ = f; }
    bool can_release_tiles() const noexcept { return tiles_.ok() && !tripped(); }
    uint64_t tile_releases() const noexcept { return tile_releases_; }
    // Only offscreens this sandbox created may have their storage dropped (never a CSP layer cache).
    bool owns_offscreen(const void* off) const noexcept {
        return off != nullptr && (off == scratch_src_.ptr || off == scratch_dst_.ptr);
    }

    // Drops the storage of the tile containing pixel (x, y) of a sandbox-owned scratch offscreen (UI thread).
    Status release_scratch_tile(const UiThreadToken& ui, void* off, int32_t x, int32_t y) noexcept {
        if (!can_release_tiles() || !owns_offscreen(off) || x < 0 || y < 0) return refuse();
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return refuse();
        uint32_t code = 0u;
        const int st = sandbox_detail::seh_tile_release(tiles_, off, x, y, code);
        if (st == sandbox_detail::kProbeFaulted) return trip("PWOffscreen::ReleaseTile (scratch)", code);
        if (st != sandbox_detail::kProbeOk) return refuse();
        ++tile_releases_;
        return Status::Ok;
    }
    // Drops every tile of a sandbox-owned scratch offscreen (CSP no-ops it while a TileAcc lock is live).
    Status release_scratch_all_tiles(const UiThreadToken& ui, void* off) noexcept {
        if (!can_release_tiles() || !owns_offscreen(off)) return refuse();
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return refuse();
        uint32_t code = 0u;
        const int st = sandbox_detail::seh_tile_release_all(tiles_, off, code);
        if (st == sandbox_detail::kProbeFaulted) return trip("PWOffscreen::ReleaseAllTiles (scratch)", code);
        ++tile_releases_;
        return Status::Ok;
    }
    // Telemetry probe (gp_proxy_scratch_tiles_live): is the tile at pixel (x, y) still backed by storage?
    Status scratch_tile_allocated(const UiThreadToken& ui, void* off, int32_t x, int32_t y, bool& out) noexcept {
        out = false;
        if (!can_release_tiles() || !owns_offscreen(off) || x < 0 || y < 0) return refuse();
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return refuse();
        uint32_t code = 0u;
        int32_t v = 0;
        const int st = sandbox_detail::seh_tile_is_allocated(tiles_, off, x, y, v, code);
        if (st == sandbox_detail::kProbeFaulted) return trip("PWOffscreen::IsTileAllocated (scratch)", code);
        out = (v != 0);
        return Status::Ok;
    }

    // I-TEARDOWN: per-session scratch dies on the UI thread (Idle / SettleBlitDone / DisableOrStockMode).
    // Never called from DllMain; after an I-SEH-LATCH trip the handles are dropped, never released.
    void release_scratch(const UiThreadToken& ui) noexcept {
        if (!has_scratch()) return;
        if (ui.tid() == 0u || ui.tid() != static_cast<uint32_t>(::GetCurrentThreadId())) return;
        if (tripped() || !probe_.sp_dtor) { scratch_src_ = CspSpRaw{}; scratch_dst_ = CspSpRaw{}; return; }
        uint32_t code = 0u;
        const int a = sandbox_detail::seh_release_sp(probe_, scratch_src_, code);
        const int b = sandbox_detail::seh_release_sp(probe_, scratch_dst_, code);
        if (a == sandbox_detail::kProbeFaulted || b == sandbox_detail::kProbeFaulted) trip("SharedPtr::Dtor (probe scratch)", code);
    }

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
    CorrectionProbeFns probe_{};
    CspSpRaw         scratch_src_{};   // PR 2A per-session probe scratch (UI thread only)
    CspSpRaw         scratch_dst_{};
    uint64_t         probes_ = 0u;
    ProofProbeFns    proof_{};          // PR 2B
    TileReleaseFns   tiles_{};          // PR 3A
    uint64_t         tile_releases_ = 0u;
    uint64_t         proof_probes_ = 0u;
};

// ============================================================================
// PR 2A: UI-thread LUT resolve of every NodeKind::AdjustLut layer (pure over a probe callback)
// ============================================================================

// Cached certified table of one correction layer (keyed by layer pointer; content-addressed in LutBank).
struct AdjustCacheEntry {
    LutTable table{};
    LutCert  cert{};
    LutClass cls = LutClass::ProbeFailed;
    uint64_t last_frame = 0ULL;
    // PR 2B: 3D-coupled correction (cls == Coupled3D). `recheck3` = exact recheck_probe() RGB at bake time,
    // kept for uncertified tables too (an unchanged kernel is never re-baked every frame).
    Lut3DTable            t3{};
    LutCert               c3{};
    std::vector<uint32_t> recheck3;
};

struct AdjustResolveStats {
    uint32_t layers      = 0u;
    uint32_t lowered     = 0u;
    uint32_t bakes       = 0u;   // full classify + certify runs
    uint32_t rebakes     = 0u;   // full bakes triggered by a failed ramp recheck (I-LUT-EXACT-INVAL)
    uint32_t rechecks    = 0u;   // exact 256-step ramp + sentinel checks
    uint32_t uncertified = 0u;   // 3D / spatial / alpha-coupled / probe failure / no slot
    uint32_t lut3d_bakes = 0u;   // PR 2B: tetrahedral 3D bakes (18^3, then 52^3 if needed)
    uint32_t lut3d_lowered = 0u; // PR 2B: layers lowered through a 3D LUT this pass
    uint32_t lut3d_uncertified = 0u;
    AdjustVerdict first_reject = AdjustVerdict::Pending;
};

inline AdjustVerdict adjust_verdict_of(LutClass c) noexcept {
    switch (c) {
        case LutClass::Lut1D:
        case LutClass::Luma:         return AdjustVerdict::Lowered;
        case LutClass::Coupled3D:    return AdjustVerdict::Coupled3D;
        case LutClass::Spatial:      return AdjustVerdict::Spatial;
        case LutClass::AlphaCoupled: return AdjustVerdict::AlphaCoupled;
        default:                     return AdjustVerdict::ProbeFailed;
    }
}

// Resolve every AdjustLut layer of `scene`: recheck the cached table (full 256-step ramp + sentinels) or
// bake it, then place it in a LutBank slot. `probe(layer_ptr, layer_ctrl, in, out, n, fill)` -> bool.
// Returns false (and sets scene.ineligible) if any layer cannot be lowered: the frame goes Stock.
// Census scenes are never probed (I-CENSUS-PURE).
// PR 2B: `bank3d` (nullptr / 0 slots = no 3D) receives certified tetrahedral tables of Coupled3D layers
// when pol.lut3d_enabled().
template <typename ProbeFn>
bool resolve_adjust_luts(FrameScene& scene, LutBank& bank, Lut3DBank* bank3d, const FeaturePolicy& pol,
                         std::unordered_map<uint64_t, AdjustCacheEntry>& cache, ProbeFn&& probe,
                         AdjustResolveStats& st) {
    st = AdjustResolveStats{};
    if (scene.adjust_count == 0u) { scene.adjust_hash = 0ULL; return true; }
    if (scene.census) return false;
    struct Ctx { std::remove_reference_t<ProbeFn>* fn; uint64_t layer; uintptr_t ctrl; };
    const ProbeCb20Fn thunk = [](void* c, const uint32_t* in, uint32_t* out, uint32_t n, uint32_t fill) noexcept -> bool {
        auto* x = static_cast<Ctx*>(c);
        return (*x->fn)(static_cast<uintptr_t>(x->layer), x->ctrl, in, out, n, fill);
    };
    bool all_ok = true;
    for (LayerState& ls : scene.layers) {
        if (ls.kind != NodeKind::AdjustLut) continue;
        ++st.layers;
        ls.adjust = AdjustSpec{};
        AdjustVerdict v = AdjustVerdict::ProbeFailed;
        if (pol.effective(FeatureId::TonalCorrection) != Rung::Stock) {
            Ctx ctx{ &probe, ls.layer_id, ls.layer_ctrl };
            AdjustCacheEntry& ce = cache[ls.layer_id];
            const bool can3d = pol.lut3d_enabled() && bank3d != nullptr && bank3d->slots() > 0u;
            bool ok = false;
            bool known = false; // recheck proved the cached verdict still holds
            if (ce.cert.certified) {
                ++st.rechecks;
                ok = LutBaker::recheck(thunk, &ctx, ce.table, ce.cert);
                known = ok;
                if (!ok) ++st.rebakes;
            } else if (ce.cls == LutClass::Coupled3D && !ce.recheck3.empty() && can3d) {
                ++st.rechecks; // I-LUT-EXACT-INVAL: one exact 8192-px probe (all 18^3 nodes + sentinels)
                known = Lut3DBaker::recheck(thunk, &ctx, ce.recheck3);
                ok = known && ce.c3.certified;
                if (!known) ++st.rebakes;
            }
            if (!known) {
                ++st.bakes;
                const LutBaker::Result r = LutBaker::bake(thunk, &ctx);
                ce.table = r.table;
                ce.cert  = r.cert;
                ce.cls   = r.cls;
                ce.t3    = Lut3DTable{};
                ce.c3    = LutCert{};
                ce.recheck3.clear();
                ok = r.cert.certified;
                if (!ok && r.cls == LutClass::Coupled3D && can3d) {
                    ++st.lut3d_bakes;
                    Lut3DBaker::Result r3 = Lut3DBaker::bake(thunk, &ctx);
                    if (r3.cls == LutClass::Coupled3D) {
                        ce.t3       = std::move(r3.table);
                        ce.c3       = r3.cert;
                        ce.recheck3 = std::move(r3.recheck_ref);
                        ok = ce.c3.certified;
                    } else {
                        ce.cls = LutClass::ProbeFailed;
                    }
                }
            }
            ce.last_frame = bank.frame();
            v = adjust_verdict_of(ce.cls);
            const bool is3d = (ce.cls == LutClass::Coupled3D) && ce.c3.certified && can3d && ok;
            if (ce.cls == LutClass::Coupled3D && can3d) {
                v = is3d ? AdjustVerdict::Lowered : AdjustVerdict::Uncertified3D;
                if (!is3d) ++st.lut3d_uncertified;
            }
            if (!ok && v == AdjustVerdict::Lowered) v = AdjustVerdict::ProbeFailed;
            if (v == AdjustVerdict::Lowered && is3d) {
                const uint32_t slot = bank3d->acquire(ce.t3, ce.c3.content_hash);
                if (slot == Lut3DBank::kNoSlot) {
                    v = AdjustVerdict::SlotExhausted;
                } else {
                    ls.adjust.kind         = ce.c3.kind;
                    ls.adjust.luma         = LumaFn::Trunc;
                    ls.adjust.slot         = static_cast<uint16_t>(slot);
                    ls.adjust.content_hash = ce.c3.content_hash;
                    ++st.lut3d_lowered;
                }
            } else if (v == AdjustVerdict::Lowered) {
                const uint32_t slot = bank.acquire(ce.table, ce.cert.content_hash);
                if (slot == LutBank::kNoSlot) {
                    v = AdjustVerdict::SlotExhausted;
                } else {
                    ls.adjust.kind         = ce.cert.kind;
                    ls.adjust.luma         = ce.cert.luma;
                    ls.adjust.slot         = static_cast<uint16_t>(slot);
                    ls.adjust.content_hash = ce.cert.content_hash;
                }
            }
        }
        const LayerPlan pl = plan_adjust(v, pol); // sole decision point for the layer's rung
        if (pl.rejected()) {
            ++st.uncertified;
            if (st.first_reject == AdjustVerdict::Pending) st.first_reject = v;
            if (all_ok) {
                scene.ineligible.feature_mask   |= pl.inelig;
                scene.ineligible.first_layer     = ls.layer_id;
                scene.ineligible.reject_branch   = 10u; // UI-thread LUT resolve
                scene.ineligible.reject_feature  = static_cast<uint8_t>(pl.feature);
            }
            all_ok = false;
            continue;
        }
        ++st.lowered;
        scene.rung_mask |= (1u << static_cast<uint32_t>(pl.rung));
    }
    // Drop cache entries of layers not seen for a while (bounded memory; tables are cheap to re-bake).
    if (cache.size() > 256u) {
        for (auto it = cache.begin(); it != cache.end();) {
            if (it->second.last_frame + 600u < bank.frame()) it = cache.erase(it); else ++it;
        }
    }
    if (all_ok && adjust_needs_stock(scene)) {
        scene.ineligible.feature_mask |= kIneligCorrectionLayer;
        scene.ineligible.reject_branch = 10u;
        all_ok = false;
    }
    scene.adjust_hash = scene_adjust_hash(scene);
    return all_ok;
}

// PR 2A signature (no 3D bank): color-coupled corrections stay Stock.
template <typename ProbeFn>
bool resolve_adjust_luts(FrameScene& scene, LutBank& bank, const FeaturePolicy& pol,
                         std::unordered_map<uint64_t, AdjustCacheEntry>& cache, ProbeFn&& probe,
                         AdjustResolveStats& st) {
    return resolve_adjust_luts(scene, bank, static_cast<Lut3DBank*>(nullptr), pol, cache, std::forward<ProbeFn>(probe), st);
}

// I-LUT-EXACT-INVAL for frames that are NOT rebuilt (Same-Frame Reuse / async pre-plan): re-probe every
// resolved AdjustLut layer's full ramp + sentinels against its cached table. False = something changed.
template <typename ProbeFn>
bool recheck_adjust_luts(const FrameScene& scene, const std::unordered_map<uint64_t, AdjustCacheEntry>& cache,
                         ProbeFn&& probe, uint32_t& rechecks) {
    rechecks = 0u;
    if (scene.adjust_count == 0u) return true;
    struct Ctx { std::remove_reference_t<ProbeFn>* fn; uint64_t layer; uintptr_t ctrl; };
    const ProbeCb20Fn thunk = [](void* c, const uint32_t* in, uint32_t* out, uint32_t n, uint32_t fill) noexcept -> bool {
        auto* x = static_cast<Ctx*>(c);
        return (*x->fn)(static_cast<uintptr_t>(x->layer), x->ctrl, in, out, n, fill);
    };
    for (const LayerState& ls : scene.layers) {
        if (ls.kind != NodeKind::AdjustLut) continue;
        auto it = cache.find(ls.layer_id);
        if (!ls.adjust.active() || it == cache.end()) return false;
        Ctx ctx{ &probe, ls.layer_id, ls.layer_ctrl };
        if (ls.adjust.is_3d()) {
            // PR 2B: exact 18^3-node + sentinel probe against the bake-time reference.
            if (it->second.c3.content_hash != ls.adjust.content_hash || !it->second.c3.certified) return false;
            ++rechecks;
            if (!Lut3DBaker::recheck(thunk, &ctx, it->second.recheck3)) return false;
            continue;
        }
        if (it->second.cert.content_hash != ls.adjust.content_hash) return false;
        ++rechecks;
        if (!LutBaker::recheck(thunk, &ctx, it->second.table, it->second.cert)) return false;
    }
    return true;
}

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
