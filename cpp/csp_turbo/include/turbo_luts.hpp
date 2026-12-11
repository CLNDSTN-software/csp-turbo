#pragma once

#include <cstdint>

namespace csp_turbo {

// Precomputed L2-resident tables eliminating all hardware div/idiv instructions
// from Normal and Multiply 2D compositing kernels.
struct alignas(64) TurboLuts {
    // Indexed by [sa][da] for sa in 0..255, da in 0..255:
    //   t_base = ((sa * 257) + 1) >> 1
    //   out_a  = (t_base * 255 + (32768 - t_base) * da) >> 15
    //   blend_t = (da < 255 && da > 0 && sa > 0 && sa < 255) ? (t_base * 255) / out_a : t_base
    uint8_t  normal_out_a[256][256];     // 64 KiB
    uint16_t normal_blend_t[256][256];   // 128 KiB

    // For composite_alpha == 0 or da == 255: t_base[sa] = ((sa * 257) + 1) >> 1
    uint16_t t_q15[256];

    // For Multiply: out_a_mult[sa][da] = da + (((255 - da) * sa + 127) / 255)
    uint8_t  mult_out_a[256][256];       // 64 KiB

    // For Multiply: denom[oa] = oa * 65025, inv_denom[oa] = nextafter(1.0 / double(oa * 65025), 1.0)
    // Exactness proof: |q| <= 255, denom <= 16.58M => 255 * 2^-52 = 5.66e-14 << 6.03e-8 = 1/denom,
    // so trunc(double(num) * inv_denom) is 100% bit-exact with hardware 64-bit idiv for ALL inputs!
    int64_t  mult_denom[256];
    int64_t  mult_half[256];
    double   mult_half_d[256];
    double   mult_inv_denom[256];

    // For template blend modes (1 Darken, 4 Linear Burn, 5 Subtract, 7 Lighten, 8 Screen,
    // 11 Add, 12 Add Glow, 14 Overlay, 16 Hard Light, 21 Difference):
    //   oa = mult_out_a[sa][da]
    //   tpl_w_sa[sa][da] = min((sa << 15) / oa, 32767)
    //   tpl_w_da[sa][da] = min((da << 15) / oa, 32767)
    uint16_t tpl_w_sa[256][256];         // 128 KiB
    uint16_t tpl_w_da[256][256];         // 128 KiB
};

extern TurboLuts g_luts;

} // namespace csp_turbo
