#pragma once
// Engine 83 (GPU Timeline) — strong unit types and the exact CSP 5.2.1.0 rounding rules.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/ (verify_csp_turbo_dll.py lints this).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <emmintrin.h>

#include <bit>
#include <cmath>
#include <cstdint>

namespace csp_turbo::tlg {

// Logical (CSP view-space, pre-DPI) and device (window pixel) coordinates never mix silently.
struct LogPx { int32_t v = 0; };
struct DevPx { int32_t v = 0; };

// DPI scale as CSP's double, plus a quarter-unit view (100% = 4, 125% = 5, 150% = 6, 200% = 8).
struct DpiScale {
    double s = 1.0;
    static DpiScale from_dpi(uint32_t dpi) noexcept {
        DpiScale d{};
        d.s = (dpi >= 48u && dpi <= 960u) ? static_cast<double>(dpi) / 96.0 : 1.0;
        return d;
    }
    static DpiScale from_quarters(uint32_t q) noexcept { DpiScale d{}; d.s = (q >= 2u && q <= 40u) ? q * 0.25 : 1.0; return d; }
    // 0 when the scale is not an exact multiple of 25%.
    uint32_t quarters() const noexcept {
        const double q = s * 4.0;
        const double r = std::floor(q + 0.5);
        return (std::fabs(q - r) < 1e-9 && r >= 1.0 && r <= 64.0) ? static_cast<uint32_t>(r) : 0u;
    }
    bool is_integer() const noexcept { return std::fabs(s - std::floor(s + 0.5)) < 1e-9; }
    bool is_one() const noexcept { return std::fabs(s - 1.0) < 1e-9; }
    bool operator==(const DpiScale& o) const noexcept { return s == o.s; }
};

// Bit-exact constants of FrameToPixelX 0x302A570 (Gate G-TL Q3).
inline constexpr uint64_t kEpsPosBits = 0x3E45798EE2308C3Aull;   // 1e-8
inline constexpr uint64_t kEpsNegBits = 0x3FEFFFFFFAA19C47ull;   // 0.99999999

// round_eps: the inlined rounding CSP uses for every logical->device scale (56 call sites) and the tail of
// FrameToPixelX. Positive (and +-0, NaN) values truncate after +1e-8; negative values take trunc(p - 0.99999999).
// cvttsd2si semantics: NaN / overflow -> INT32_MIN (never UB, unlike a C++ cast).
inline int32_t round_eps(double p) noexcept {
    p = (p >= 0.0 || p != p) ? p + std::bit_cast<double>(kEpsPosBits)
                             : p - std::bit_cast<double>(kEpsNegBits);
    return _mm_cvttsd_si32(_mm_set_sd(p));
}

// PWTimeControllBarView FrameToPixelX (0x302A570), bit-exact: fw <= 0 or NaN -> 0.
inline int32_t frame_to_px(double frame, double fw) noexcept {
    if (!(fw > 0.0)) return 0;
    return round_eps(frame * fw);
}

inline DevPx dpi_round(LogPx v, DpiScale s) noexcept { return DevPx{ round_eps(static_cast<double>(v.v) * s.s) }; }
inline int32_t dpi_round_i(int32_t v, DpiScale s) noexcept { return round_eps(static_cast<double>(v) * s.s); }

// How PWView::ConvertToWindow coordinates relate to window (client) pixels. Logical: device = round_eps(v*s)
// per edge. Device: already client pixels. Detected at harvest time from CSP's own cache dimensions; at 100%
// both agree. Unknown keeps legacy (identity) behaviour.
enum class CoordModel : uint8_t { Unknown = 0, Logical = 1, Device = 2 };

inline RECT rect_to_device(const RECT& r, DpiScale s, CoordModel m) noexcept {
    if (m != CoordModel::Logical || s.is_one()) return r;
    return RECT{ dpi_round_i(r.left, s), dpi_round_i(r.top, s), dpi_round_i(r.right, s), dpi_round_i(r.bottom, s) };
}

// Q5: the cache offscreen is round_eps(x1*s) - round_eps(x0*s) wide, while the +0x1D8 blit's destination width is
// round_eps(w*s) (x, y, w, h scaled independently). At 100% / 200% they agree; at 125% / 150% they may differ by
// one column / row, which CSP's mode-2 functor nearest-stretches.
inline int32_t cache_extent(int32_t a0, int32_t a1, DpiScale s) noexcept { return dpi_round_i(a1, s) - dpi_round_i(a0, s); }
inline int32_t blit_extent(int32_t a0, int32_t a1, DpiScale s) noexcept { return dpi_round_i(a1 - a0, s); }

// Nearest-neighbour source index for a destination offset (integer floor of dst*src/dst_w). Identity when equal.
inline int32_t nn_src_index(int32_t dst_rel, int32_t src_extent, int32_t dst_extent) noexcept {
    if (dst_extent <= 0 || src_extent <= 0) return 0;
    if (src_extent == dst_extent) return dst_rel;
    const int64_t v = (static_cast<int64_t>(dst_rel) * src_extent) / dst_extent;
    return static_cast<int32_t>(v < 0 ? 0 : (v >= src_extent ? src_extent - 1 : v));
}

// CSP BlendPixel (0x34AC900) opaque-destination branch (dA == 255): c = floor((d*(255-a) + s*a) / 255).
// Used by the stretched mode-2 blit functor (0x1B06350) and by FillRect (0x34AD3C2 -> 0x34AC660, playhead band).
inline uint8_t blend_opaque(uint32_t d, uint32_t s, uint32_t a) noexcept {
    return static_cast<uint8_t>((d * (255u - a) + s * a) / 255u);
}

// CSP 1:1 blit path: vcall +0x1D8 (0x1B0BD70) dispatches to vtbl+0x1B0 (0x1B0D500) -> PWOffscreen::Composite
// (0x345F9B0) -> PWBlockRender Normal 100% (0x3494C70 / 0x3494F10) whenever dst_w == src_w && dst_h == src_h.
// Q15 fixed-point over opaque destination: w = (a*257 + 1) >> 1, c = (d*(32768 - w) + s*w + 16384) >> 15.
inline uint8_t blend_opaque_q15(uint32_t d, uint32_t s, uint32_t a) noexcept {
    const uint32_t w = (a * 257u + 1u) >> 1;
    return static_cast<uint8_t>((d * (32768u - w) + s * w + 16384u) >> 15);
}

// Out-of-range dimming kernel 0x3494690 (Gate 4.4): opacity 127/256, mode Normal, destination alpha preserved,
// empty destination cells skipped. Returns the new colour channel (unchanged when skipped).
inline uint8_t dim_kernel(uint32_t d, uint32_t s, uint32_t s_a, uint32_t d_a) noexcept {
    if (s_a == 0u || d_a == 0u) return static_cast<uint8_t>(d);
    const uint32_t a = (s_a * 127u) >> 8;
    const uint32_t w = (a * 257u + 1u) >> 1;
    return static_cast<uint8_t>((d * (32768u - w) + s * w + 16384u) >> 15);
}

} // namespace csp_turbo::tlg
