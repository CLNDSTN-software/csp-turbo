// Dual-compiled C++20 + HLSL SM 5.0 exact integer CSP 5.2.1.0 blend kernels.
// Single source of truth for BOTH GPU compute (`cs_tile_vm`) and CPU reference (`ref_interpret`).
// Every formula verified instruction-for-instruction against CLIPStudioPaint.exe & kernels_ref.cpp.
//
// Packed pixel format (uint32): B | (G << 8) | (R << 16) | (A << 24)  (straight alpha).
//
// X-macro capability table: GP_BLEND_MODES(X) -> X(Name, CspId)
// Covers all 29 CSP 5.2.1.0 blend modes (0..26, 29, 30, 36).

#ifndef GP_HLSL
#  pragma once
#  include <cmath>
#  include <cstdint>
#  define GP_U32            uint32_t
#  define GP_I32            int32_t
#  define GP_FLT            float
#  define GP_BOOL           bool
#  define GP_INLINE         static inline
#  define GP_MIN(a, b)      ((a) < (b) ? (a) : (b))
#  define GP_MAX(a, b)      ((a) > (b) ? (a) : (b))
#  define GP_CLAMP_I(v,l,h) ((v) < (l) ? (l) : ((v) > (h) ? (h) : (v)))
#  define GP_SQRT(x)        std::sqrt(x)
#  define GP_FLOOR(x)       std::floor(x)
#  define GP_INOUT(T)       T&
#  define GP_OUT(T)         T&
#else
#  define GP_U32            uint
#  define GP_I32            int
#  define GP_FLT            float
#  define GP_BOOL           bool
#  define GP_INLINE
#  define GP_MIN(a, b)      min((a), (b))
#  define GP_MAX(a, b)      max((a), (b))
#  define GP_CLAMP_I(v,l,h) clamp((v), (l), (h))
#  define GP_SQRT(x)        sqrt(x)
#  define GP_FLOOR(x)       floor(x)
#  define GP_INOUT(T)       inout T
#  define GP_OUT(T)         out T
#endif

#ifndef GP_BLEND_MODES
#define GP_BLEND_MODES(X) \
    X(Normal,       0)  \
    X(Darken,       1)  \
    X(Multiply,     2)  \
    X(ColorBurn,    3)  \
    X(LinearBurn,   4)  \
    X(Subtract,     5)  \
    X(DarkerColor,  6)  \
    X(Lighten,      7)  \
    X(Screen,       8)  \
    X(ColorDodge,   9)  \
    X(GlowDodge,    10) \
    X(Add,          11) \
    X(AddGlow,      12) \
    X(LighterColor, 13) \
    X(Overlay,      14) \
    X(SoftLight,    15) \
    X(HardLight,    16) \
    X(VividLight,   17) \
    X(LinearLight,  18) \
    X(PinLight,     19) \
    X(HardMix,      20) \
    X(Difference,   21) \
    X(Exclusion,    22) \
    X(Hue,          23) \
    X(Saturation,   24) \
    X(Color,        25) \
    X(Brightness,   26) \
    X(Behind,       29) \
    X(Copy,         30) \
    X(Divide,       36)
#endif

// X-macro VM opcode table: GP_OPCODES(X) -> X(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef)
// Single source of truth for `gp::OpCode` (C++), the `GP_OP_*` HLSL constants used by `cs_tile_vm`,
// `op_produces_src()` and `op_quad0_is_pageref()` (I-QUAD0: only Quad0IsPageRef ops may carry a
// PendingMemo/PageRef in quad[0]). Colorize (PR 1D) and Adjust (PR 2A 1D/Luma, PR 2B 3D) keep quad[0] == 0.
#ifndef GP_OPCODES
#define GP_OPCODES(X) \
    X(Src,      GP_OP_SRC,       0, 1, 1) \
    X(Mask,     GP_OP_MASK,      1, 0, 1) \
    X(Blend,    GP_OP_BLEND,     2, 0, 0) \
    X(Push,     GP_OP_PUSH,      3, 0, 0) \
    X(PopSrc,   GP_OP_POP_SRC,   4, 1, 0) \
    X(LoadAcc,  GP_OP_LOAD_ACC,  5, 0, 1) \
    X(SaveAcc,  GP_OP_SAVE_ACC,  6, 0, 1) \
    X(SaveSrc,  GP_OP_SAVE_SRC,  7, 0, 1) \
    X(Store,    GP_OP_STORE,     8, 0, 0) \
    X(Colorize, GP_OP_COLORIZE,  9, 0, 0) \
    X(Adjust,   GP_OP_ADJUST,   10, 1, 0)
#endif

#ifdef GP_HLSL
#define GP_OP_HLSL_DECL(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef) static const uint HlslName = (Id);
GP_OPCODES(GP_OP_HLSL_DECL)
#undef GP_OP_HLSL_DECL
#endif

GP_INLINE GP_U32 gp_pack_bgra(GP_U32 b, GP_U32 g, GP_U32 r, GP_U32 a) {
    return (b & 0xFFu) | ((g & 0xFFu) << 8) | ((r & 0xFFu) << 16) | ((a & 0xFFu) << 24);
}

GP_INLINE void gp_unpack_bgra(GP_U32 px, GP_OUT(GP_U32) b, GP_OUT(GP_U32) g, GP_OUT(GP_U32) r, GP_OUT(GP_U32) a) {
    b = px & 0xFFu;
    g = (px >> 8) & 0xFFu;
    r = (px >> 16) & 0xFFu;
    a = (px >> 24) & 0xFFu;
}

// Exact 32x32 -> 64-bit unsigned multiply using 16-bit limbs (identical in C++ & HLSL SM5)
GP_INLINE void gp_umul64(GP_U32 a, GP_U32 b, GP_OUT(GP_U32) hi, GP_OUT(GP_U32) lo) {
    GP_U32 a0 = a & 0xFFFFu;
    GP_U32 a1 = a >> 16;
    GP_U32 b0 = b & 0xFFFFu;
    GP_U32 b1 = b >> 16;
    GP_U32 p00 = a0 * b0;
    GP_U32 p01 = a0 * b1;
    GP_U32 p10 = a1 * b0;
    GP_U32 p11 = a1 * b1;
    GP_U32 mid1 = (p00 >> 16) + (p01 & 0xFFFFu) + (p10 & 0xFFFFu);
    lo = (p00 & 0xFFFFu) | ((mid1 & 0xFFFFu) << 16);
    hi = p11 + (p01 >> 16) + (p10 >> 16) + (mid1 >> 16);
}

GP_INLINE GP_BOOL gp_u64_ge(GP_U32 a_hi, GP_U32 a_lo, GP_U32 b_hi, GP_U32 b_lo) {
    return (a_hi > b_hi) || (a_hi == b_hi && a_lo >= b_lo);
}

GP_INLINE void gp_u64_add32(GP_INOUT(GP_U32) hi, GP_INOUT(GP_U32) lo, GP_U32 v) {
    GP_U32 nlo = lo + v;
    if (nlo < lo) hi += 1u;
    lo = nlo;
}

GP_INLINE void gp_u64_sub32(GP_INOUT(GP_U32) hi, GP_INOUT(GP_U32) lo, GP_U32 v) {
    if (lo < v) hi -= 1u;
    lo -= v;
}

// Exact bit-for-bit Multiply signed quotient matching kernels_ref.cpp lines 355..364:
//   num   = int64(term) * eff_da + (denom >> 1)    (term in [-16581375, +16581375], eff_da in [1,255])
//   denom = out_a * 65025                          (denom in [65025, 16581375])
//   q     = num / denom                            (truncating toward zero; |q| <= 255)
GP_INLINE GP_U32 gp_multiply_channel_exact(GP_U32 s, GP_U32 d, GP_U32 sa, GP_U32 eff_da, GP_U32 denom) {
    GP_I32 term = GP_I32(s) * 65025 - ((GP_I32(s) - 255) * GP_I32(sa) + 65025) * GP_I32(d);
    GP_U32 half_d = denom >> 1;

    GP_U32 abs_hi = 0u;
    GP_U32 abs_lo = 0u;
    GP_BOOL neg = false;
    if (term >= 0) {
        gp_umul64(GP_U32(term), eff_da, abs_hi, abs_lo);
        gp_u64_add32(abs_hi, abs_lo, half_d);
    } else {
        GP_U32 mag_hi = 0u, mag_lo = 0u;
        gp_umul64(GP_U32(-term), eff_da, mag_hi, mag_lo);
        if (mag_hi > 0u || mag_lo > half_d) {
            neg = true;
            abs_hi = mag_hi;
            abs_lo = mag_lo;
            gp_u64_sub32(abs_hi, abs_lo, half_d);
        } else {
            neg = false;
            abs_hi = 0u;
            abs_lo = half_d - mag_lo;
        }
    }

    // Exact unsigned 64/32 division for quotient in [0..511]:
    // Initial estimate from float is within +/-1; refine with exact 64-bit comparison.
    GP_FLT f_num = GP_FLT(abs_hi) * 4294967296.0f + GP_FLT(abs_lo);
    GP_U32 q = GP_U32(GP_FLOOR(f_num / GP_FLT(denom)));
    GP_U32 p_hi = 0u, p_lo = 0u;
    gp_umul64(q, denom, p_hi, p_lo);
    if (!gp_u64_ge(abs_hi, abs_lo, p_hi, p_lo)) {
        q -= 1u;
        gp_umul64(q, denom, p_hi, p_lo);
    }
    if (!gp_u64_ge(abs_hi, abs_lo, p_hi, p_lo)) {
        q -= 1u;
    } else {
        GP_U32 p2_hi = 0u, p2_lo = 0u;
        gp_umul64(q + 1u, denom, p2_hi, p2_lo);
        if (gp_u64_ge(abs_hi, abs_lo, p2_hi, p2_lo)) {
            q += 1u;
            gp_umul64(q + 1u, denom, p2_hi, p2_lo);
            if (gp_u64_ge(abs_hi, abs_lo, p2_hi, p2_lo)) {
                q += 1u;
            }
        }
    }

    GP_I32 sq = neg ? -GP_I32(q) : GP_I32(q);
    GP_I32 res = GP_I32(s) - sq;
    return GP_U32(GP_CLAMP_I(res, 0, 255));
}

// Exact CSP Q16 luminance (0x1434D26A0): (r*0x4CCD + g*0x970A + b*0x1C29 + 0x8000) >> 16
GP_INLINE GP_I32 gp_lum_q16(GP_I32 r, GP_I32 g, GP_I32 b) {
    return (r * 0x4CCD + g * 0x970A + b * 0x1C29 + 0x8000) >> 16;
}

GP_INLINE GP_I32 gp_sdiv_round_u(GP_I32 num, GP_U32 denom) {
    GP_U32 half_d = denom >> 1;
    if (num >= 0) {
        return GP_I32((GP_U32(num) + half_d) / denom);
    }
    return -GP_I32((GP_U32(-num) + half_d) / denom);
}

// Exact CSP SetLum + ClipColor (0x1434D2800)
GP_INLINE void gp_set_lum(GP_INOUT(GP_I32) r, GP_INOUT(GP_I32) g, GP_INOUT(GP_I32) b, GP_I32 target_l) {
    GP_I32 cur_l = gp_lum_q16(r, g, b);
    GP_I32 delta = target_l - cur_l;
    r += delta; g += delta; b += delta;
    GP_I32 mn = GP_MIN(r, GP_MIN(g, b));
    if (mn < 0) {
        GP_I32 denom = target_l - mn;
        if (denom > 0) {
            GP_U32 ud = GP_U32(denom);
            r = target_l + gp_sdiv_round_u((r - target_l) * target_l, ud);
            g = target_l + gp_sdiv_round_u((g - target_l) * target_l, ud);
            b = target_l + gp_sdiv_round_u((b - target_l) * target_l, ud);
        }
    }
    GP_I32 mx = GP_MAX(r, GP_MAX(g, b));
    if (mx > 255) {
        GP_I32 denom = mx - target_l;
        if (denom > 0) {
            GP_U32 ud = GP_U32(denom);
            GP_I32 num_s = 255 - target_l;
            r = target_l + gp_sdiv_round_u((r - target_l) * num_s, ud);
            g = target_l + gp_sdiv_round_u((g - target_l) * num_s, ud);
            b = target_l + gp_sdiv_round_u((b - target_l) * num_s, ud);
        }
    }
    r = GP_CLAMP_I(r, 0, 255);
    g = GP_CLAMP_I(g, 0, 255);
    b = GP_CLAMP_I(b, 0, 255);
}

GP_INLINE void gp_set_sat(GP_INOUT(GP_I32) r, GP_INOUT(GP_I32) g, GP_INOUT(GP_I32) b, GP_I32 sat) {
    GP_I32 mn = GP_MIN(r, GP_MIN(g, b));
    GP_I32 mx = GP_MAX(r, GP_MAX(g, b));
    if (mx <= mn) {
        r = 0; g = 0; b = 0;
        return;
    }
    GP_U32 span = GP_U32(mx - mn);
    GP_U32 half_s = span >> 1;
    r = GP_I32((GP_U32(r - mn) * GP_U32(sat) + half_s) / span);
    g = GP_I32((GP_U32(g - mn) * GP_U32(sat) + half_s) / span);
    b = GP_I32((GP_U32(b - mn) * GP_U32(sat) + half_s) / span);
}

// Per-channel CSP blend math (all unsigned divides for SM5 speed & exactness)
GP_INLINE GP_U32 gp_blend_channel(GP_U32 mode, GP_U32 s, GP_U32 d) {
    if (mode == 1u) { // Darken
        return GP_MIN(s, d);
    } else if (mode == 3u) { // Color Burn (0x143487C3B)
        if (d + s < 255u) return 0u;
        if (s == 0u || d >= 255u) return 255u;
        return 255u - (65025u - d * 255u) / s;
    } else if (mode == 4u) { // Linear Burn
        return (s + d > 255u) ? (s + d - 255u) : 0u;
    } else if (mode == 5u) { // Subtract
        return (d > s) ? (d - s) : 0u;
    } else if (mode == 7u) { // Lighten
        return GP_MAX(s, d);
    } else if (mode == 8u) { // Screen
        return s + d - ((s * d + 127u) / 255u);
    } else if (mode == 9u) { // Color Dodge (0x14348B4C7)
        if (d + s > 255u) return 255u;
        if (s >= 255u) return 0u;
        return (d * 255u) / (255u - s);
    } else if (mode == 11u) { // Add
        return GP_MIN(255u, s + d);
    } else if (mode == 12u) { // Add (Glow) - clamped after blend step
        return s + d;
    } else if (mode == 14u) { // Overlay
        if (d < 128u) return (2u * s * d + 127u) / 255u;
        return 2u * (s + d - ((s * d + 127u) / 255u)) - 255u;
    } else if (mode == 15u) { // Soft Light (0x14349B5BA)
        if (s < 128u) {
            GP_U32 sub_term = ((255u - 2u * s) * (255u - d) * d + 32512u) / 65025u;
            return (d > sub_term) ? (d - sub_term) : 0u;
        } else {
            GP_U32 k = 2u * s - 255u;
            GP_FLT df = GP_FLT(d) / 255.0f;
            if (d < 64u) {
                GP_FLT g_d = ((16.0f * df - 12.0f) * df + 3.0f) * df;
                GP_I32 add_t = GP_I32(GP_FLOOR(g_d * GP_FLT(k) + 0.5f));
                return GP_U32(GP_CLAMP_I(GP_I32(d) + add_t, 0, 255));
            } else {
                GP_FLT diff = GP_SQRT(df) - df;
                GP_I32 add_t = GP_I32(GP_FLOOR(diff * GP_FLT(k) + 0.5f));
                return GP_U32(GP_CLAMP_I(GP_I32(d) + add_t, 0, 255));
            }
        }
    } else if (mode == 16u) { // Hard Light
        if (s < 128u) return (2u * s * d + 127u) / 255u;
        return 2u * (s + d - ((s * d + 127u) / 255u)) - 255u;
    } else if (mode == 17u) { // Vivid Light (0x1434D2DC0)
        if (s == 0u || s == 255u) return s;
        GP_U32 s2 = s * 2u;
        if (s2 < 255u) {
            if (d == 255u) return 255u;
            GP_I32 num = (GP_I32(d) - 255 + GP_I32(s2)) * 255;
            if (num <= 0) return 0u;
            return GP_MIN(255u, (GP_U32(num) + (s2 >> 1)) / s2);
        } else {
            if (d == 0u) return 0u;
            if (s2 >= 510u) return 255u;
            GP_U32 denom = 510u - s2;
            return GP_MIN(255u, (d * 255u + (denom >> 1)) / denom);
        }
    } else if (mode == 18u) { // Linear Light (0x1434D2BF0)
        return GP_U32(GP_CLAMP_I(GP_I32(d) + GP_I32(s) * 2 - 255, 0, 255));
    } else if (mode == 19u) { // Pin Light (0x1434D2CF0)
        GP_I32 s2 = GP_I32(s) * 2;
        if (s2 < 255) return GP_U32(GP_MIN(GP_I32(d), s2));
        return GP_U32(GP_MAX(GP_I32(d), s2 - 255));
    } else if (mode == 20u) { // Hard Mix (0x1434D2A50)
        GP_I32 sm = GP_I32(d) + GP_I32(s);
        if (GP_I32(d) * 2 < 255) sm -= 1;
        return (sm >= 255) ? 255u : 0u;
    } else if (mode == 21u) { // Difference
        return (d > s) ? (d - s) : (s - d);
    } else if (mode == 22u) { // Exclusion (0x1434D27A0)
        GP_I32 num = (255 - 2 * GP_I32(s)) * GP_I32(d) + 255 * GP_I32(s) + 127;
        if (num <= 0) return 0u;
        return GP_MIN(255u, GP_U32(num) / 255u);
    } else if (mode == 36u) { // Divide (0x1434D2760)
        if (d == 0u) return 0u;
        if (s == 0u) return 255u;
        return GP_MIN(255u, (d * 255u + (s >> 1)) / s);
    }
    return s;
}

// Mode 30 (Copy / Through — exact match to ref_copy_mode30_blend @ kernels_phase2_ref.cpp:346)
GP_INLINE GP_U32 gp_blend_mode30_pixel(
    GP_U32 dst_px,
    GP_U32 src_px,
    GP_U32 sb,
    GP_U32 sg,
    GP_U32 sr,
    GP_U32 raw_sa,
    GP_U32 opacity,
    GP_U32 mk1,
    GP_U32 mk2,
    GP_U32 comp_a
) {
    GP_U32 res = dst_px;
    if (mk1 != 0u && mk2 != 0u) {
        GP_U32 t = (opacity << 7); // (opacity << 15) >> 8, range 0..32768
        if (mk1 < 255u) t = (t * mk1) / 255u;
        if (mk2 < 255u) t = (t * mk2) / 255u;
        if (t >= 32768u) {
            if (comp_a != 0u) {
                res = src_px;
            } else {
                GP_U32 db0 = 0u, dg0 = 0u, dr0 = 0u, da0 = 0u;
                gp_unpack_bgra(dst_px, db0, dg0, dr0, da0);
                if (da0 != 0u) res = gp_pack_bgra(sb, sg, sr, da0);
            }
        } else if (t > 0u) {
            GP_U32 db0 = 0u, dg0 = 0u, dr0 = 0u, da0 = 0u;
            gp_unpack_bgra(dst_px, db0, dg0, dr0, da0);
            if (da0 == 0u) {
                if (comp_a != 0u) {
                    GP_U32 oa0 = (raw_sa * t + 16384u) >> 15;
                    res = gp_pack_bgra(sb, sg, sr, oa0);
                }
            } else {
                GP_U32 oa = da0;
                GP_U32 rgb_t = t;
                if (da0 < 255u) {
                    GP_U32 st = raw_sa * t;
                    GP_U32 oa_calc = (st + (32768u - t) * da0 + 16384u) >> 15;
                    rgb_t = (oa_calc != 0u) ? (st / oa_calc) : 0u;
                    if (rgb_t > 32768u) rgb_t = 32768u;
                    if (comp_a != 0u) oa = oa_calc;
                }
                GP_U32 inv = 32768u - rgb_t;
                GP_U32 ob = (sb * rgb_t + db0 * inv + 16384u) >> 15;
                GP_U32 og = (sg * rgb_t + dg0 * inv + 16384u) >> 15;
                GP_U32 or_ = (sr * rgb_t + dr0 * inv + 16384u) >> 15;
                res = gp_pack_bgra(ob, og, or_, oa);
            }
        }
    }
    return res;
}

GP_INLINE GP_U32 gp_blend_non30_pixel(
    GP_U32 dst_px,
    GP_U32 sb,
    GP_U32 sg,
    GP_U32 sr,
    GP_U32 raw_sa,
    GP_U32 blend_mode,
    GP_U32 opacity,
    GP_U32 mk1,
    GP_U32 mk2,
    GP_U32 comp_a
) {
    if (raw_sa == 0u || mk1 == 0u || mk2 == 0u) {
        return dst_px;
    }

    // Exact CSP opacity & mask alpha modulation (kernels_ref.cpp:171, 237-238):
    //   sa = (raw_sa * opacity) >> 8;  then (sa * mk) / 255u
    GP_U32 sa = (raw_sa * opacity) >> 8;
    if (mk1 < 255u) sa = (sa * mk1) / 255u;
    if (mk2 < 255u) sa = (sa * mk2) / 255u;
    if (sa == 0u) return dst_px;

    GP_U32 db = 0u, dg = 0u, dr = 0u, da = 0u;
    gp_unpack_bgra(dst_px, db, dg, dr, da);

    // Mode 29 (Behind / Destination-Over)
    if (blend_mode == 29u) {
        if (da >= 255u) return dst_px;
        if (da == 0u) {
            return (comp_a != 0u) ? gp_pack_bgra(sb, sg, sr, sa) : dst_px;
        }
        GP_U32 t_d = (da * 257u + 1u) >> 1;
        GP_U32 oa = sa + ((255u - sa) * da + 127u) / 255u;
        if (oa == 0u) return dst_px;
        GP_U32 w_d = (t_d * 255u) / oa;
        GP_U32 w_s = 32768u - w_d;
        GP_U32 ob  = (db * w_d + sb * w_s + 16384u) >> 15;
        GP_U32 og  = (dg * w_d + sg * w_s + 16384u) >> 15;
        GP_U32 or_ = (dr * w_d + sr * w_s + 16384u) >> 15;
        return gp_pack_bgra(ob, og, or_, (comp_a != 0u) ? oa : da);
    }

    // Destination transparent fast path
    if (da == 0u) {
        return (comp_a != 0u) ? gp_pack_bgra(sb, sg, sr, sa) : dst_px;
    }

    // Mode 0 (Normal): exact match to kernels_ref.cpp lines 55..65 & 191..201
    if (blend_mode == 0u) {
        if (sa >= 255u) {
            return gp_pack_bgra(sb, sg, sr, (comp_a != 0u) ? 255u : da);
        }
        GP_U32 t = (sa * 257u + 1u) >> 1;
        GP_U32 out_a = da;
        if (comp_a != 0u && da < 255u) {
            GP_U32 t255 = t * 255u;
            out_a = ((32768u - t) * da + t255) >> 15;
            if (out_a == 0u) return dst_px;
            t = t255 / out_a;
        }
        GP_U32 inv_t = 32768u - t;
        GP_U32 ob  = (sb * t + db * inv_t + 16384u) >> 15;
        GP_U32 og  = (sg * t + dg * inv_t + 16384u) >> 15;
        GP_U32 or_ = (sr * t + dr * inv_t + 16384u) >> 15;
        return gp_pack_bgra(ob, og, or_, out_a);
    }

    // Mode 2 (Multiply): 100% bit-exact match to kernels_ref.cpp lines 343..366
    if (blend_mode == 2u) {
        GP_U32 eff_da = (comp_a != 0u) ? da : 255u;
        if (sa >= 255u) {
            GP_U32 ob  = (GP_U32(((GP_I32(db) - 255) * GP_I32(eff_da) + 65025) * GP_I32(sb)) + 32512u) / 65025u;
            GP_U32 og  = (GP_U32(((GP_I32(dg) - 255) * GP_I32(eff_da) + 65025) * GP_I32(sg)) + 32512u) / 65025u;
            GP_U32 or_ = (GP_U32(((GP_I32(dr) - 255) * GP_I32(eff_da) + 65025) * GP_I32(sr)) + 32512u) / 65025u;
            return gp_pack_bgra(ob, og, or_, (comp_a != 0u) ? 255u : da);
        } else {
            GP_U32 out_a = eff_da + ((255u - eff_da) * sa + 127u) / 255u;
            GP_U32 denom = out_a * 65025u;
            GP_U32 ob  = gp_multiply_channel_exact(sb, db, sa, eff_da, denom);
            GP_U32 og  = gp_multiply_channel_exact(sg, dg, sa, eff_da, denom);
            GP_U32 or_ = gp_multiply_channel_exact(sr, dr, sa, eff_da, denom);
            return gp_pack_bgra(ob, og, or_, (comp_a != 0u) ? out_a : da);
        }
    }

    // Mode 10 (Glow Dodge): exact 0x14348C040 — pre-scale src RGB by sa BEFORE dodge
    if (blend_mode == 10u) {
        GP_U32 msb = sb, msg = sg, msr = sr;
        if (sa < 255u) {
            GP_U32 t = (sa * 257u + 1u) >> 1;
            msb = (sb * t + 16384u) >> 15;
            msg = (sg * t + 16384u) >> 15;
            msr = (sr * t + 16384u) >> 15;
        }
        GP_U32 b0 = (db + msb > 255u) ? 255u : ((msb >= 255u) ? 0u : (db * 255u) / (255u - msb));
        GP_U32 b1 = (dg + msg > 255u) ? 255u : ((msg >= 255u) ? 0u : (dg * 255u) / (255u - msg));
        GP_U32 b2 = (dr + msr > 255u) ? 255u : ((msr >= 255u) ? 0u : (dr * 255u) / (255u - msr));
        if (da >= 255u || comp_a == 0u) {
            return gp_pack_bgra(b0, b1, b2, da);
        }
        GP_U32 oa = (sa * 255u + (255u - sa) * da + 127u) / 255u;
        if (oa == 0u) return dst_px;
        GP_U32 w2 = (da << 15) / oa;
        GP_U32 iw2 = 32768u - w2;
        GP_U32 ob  = (b0 * w2 + sb * iw2 + 16384u) >> 15;
        GP_U32 og  = (b1 * w2 + sg * iw2 + 16384u) >> 15;
        GP_U32 or_ = (b2 * w2 + sr * iw2 + 16384u) >> 15;
        return gp_pack_bgra(ob, og, or_, oa);
    }

    // Blended RGB triplet (b0=B, b1=G, b2=R)
    GP_U32 b0 = sb, b1 = sg, b2 = sr;
    if (blend_mode == 6u) { // Darker Color
        GP_BOOL pick_d = gp_lum_q16(GP_I32(dr), GP_I32(dg), GP_I32(db)) <
                         gp_lum_q16(GP_I32(sr), GP_I32(sg), GP_I32(sb));
        b0 = pick_d ? db : sb; b1 = pick_d ? dg : sg; b2 = pick_d ? dr : sr;
    } else if (blend_mode == 13u) { // Lighter Color
        GP_BOOL pick_d = gp_lum_q16(GP_I32(dr), GP_I32(dg), GP_I32(db)) >
                         gp_lum_q16(GP_I32(sr), GP_I32(sg), GP_I32(sb));
        b0 = pick_d ? db : sb; b1 = pick_d ? dg : sg; b2 = pick_d ? dr : sr;
    } else if (blend_mode >= 23u && blend_mode <= 26u) { // Hue / Sat / Color / Brightness
        GP_I32 r = GP_I32(dr), g = GP_I32(dg), b = GP_I32(db);
        GP_I32 sr_i = GP_I32(sr), sg_i = GP_I32(sg), sb_i = GP_I32(sb);
        GP_I32 d_lum = gp_lum_q16(r, g, b);
        GP_I32 s_lum = gp_lum_q16(sr_i, sg_i, sb_i);
        GP_I32 d_sat = GP_MAX(r, GP_MAX(g, b)) - GP_MIN(r, GP_MIN(g, b));
        GP_I32 s_sat = GP_MAX(sr_i, GP_MAX(sg_i, sb_i)) - GP_MIN(sr_i, GP_MIN(sg_i, sb_i));
        if (blend_mode == 23u) {
            r = sr_i; g = sg_i; b = sb_i;
            gp_set_sat(r, g, b, d_sat);
            gp_set_lum(r, g, b, d_lum);
        } else if (blend_mode == 24u) {
            gp_set_sat(r, g, b, s_sat);
            gp_set_lum(r, g, b, d_lum);
        } else if (blend_mode == 25u) {
            r = sr_i; g = sg_i; b = sb_i;
            gp_set_lum(r, g, b, d_lum);
        } else {
            gp_set_lum(r, g, b, s_lum);
        }
        b0 = GP_U32(b); b1 = GP_U32(g); b2 = GP_U32(r);
    } else {
        b0 = gp_blend_channel(blend_mode, sb, db);
        b1 = gp_blend_channel(blend_mode, sg, dg);
        b2 = gp_blend_channel(blend_mode, sr, dr);
    }

    GP_BOOL additive_a  = (blend_mode == 8u || blend_mode == 16u);
    GP_BOOL clamp_after = (blend_mode == 12u);

    // Exact template alpha compositing (kernels_ref.cpp:455..498)
    if (da >= 255u || comp_a == 0u) {
        if (sa >= 255u) {
            return gp_pack_bgra(GP_MIN(255u, b0), GP_MIN(255u, b1), GP_MIN(255u, b2), da);
        }
        GP_U32 t = (sa * 257u + 1u) >> 1;
        GP_U32 inv_t = 32768u - t;
        GP_U32 o0 = (b0 * t + db * inv_t + 16384u) >> 15;
        GP_U32 o1 = (b1 * t + dg * inv_t + 16384u) >> 15;
        GP_U32 o2 = (b2 * t + dr * inv_t + 16384u) >> 15;
        if (clamp_after) {
            o0 = GP_MIN(255u, o0); o1 = GP_MIN(255u, o1); o2 = GP_MIN(255u, o2);
        }
        return gp_pack_bgra(o0, o1, o2, da);
    } else {
        GP_U32 oa = (sa * 255u + (255u - sa) * da + 127u) / 255u;
        if (oa == 0u) return dst_px;
        GP_U32 w1 = (sa << 15) / oa;
        GP_U32 iw1 = 32768u - w1;
        GP_U32 m0 = (b0 * w1 + db * iw1 + 16384u) >> 15;
        GP_U32 m1 = (b1 * w1 + dg * iw1 + 16384u) >> 15;
        GP_U32 m2 = (b2 * w1 + dr * iw1 + 16384u) >> 15;
        if (clamp_after) {
            m0 = GP_MIN(255u, m0); m1 = GP_MIN(255u, m1); m2 = GP_MIN(255u, m2);
        }
        GP_U32 w2 = (da << 15) / oa;
        GP_U32 iw2 = 32768u - w2;
        GP_U32 o0 = (m0 * w2 + sb * iw2 + 16384u) >> 15;
        GP_U32 o1 = (m1 * w2 + sg * iw2 + 16384u) >> 15;
        GP_U32 o2 = (m2 * w2 + sr * iw2 + 16384u) >> 15;
        GP_U32 out_a = additive_a ? GP_MIN(255u, sa + da) : oa;
        return gp_pack_bgra(o0, o1, o2, out_a);
    }
}

// ============================================================================
// PR 1D: OpCode::Colorize (Expression Color Gray/Mono + Layer Color tint), straight alpha (I-ALPHA).
// ============================================================================

// Exact integer form of CSP's double-precision luminance (0x1421267E0 / 0x1421B2F80 + `* 255.0` ->
// cvttsd2si, kernels_phase2_ref.cpp ref_rgb_luminance):
//   lum = trunc(clamp(((g*0.586611 + r*0.298912) + b*0.114478) / 255.0, 0, 1) * 255.0)
// The double result equals floor(S / 1e6) with S = r*298912 + g*586611 + b*114478 (< 2^28) for every one
// of the 256^3 inputs EXCEPT the two exact multiples S == 121000000 (66,142,157) and S == 97000000
// (172,42,183), where the rounded double lands just below the integer. Exhaustively verified (T8).
GP_INLINE GP_U32 gp_lum_bt601_csp(GP_U32 r, GP_U32 g, GP_U32 b) {
    GP_U32 s = r * 298912u + g * 586611u + b * 114478u;
    GP_U32 q = s / 1000000u;
    if (s == 121000000u || s == 97000000u) q -= 1u;
    return q;
}

// Colorize mode byte (TileOp::blend): [0..1] tone_mode (0 Color, 1 Gray, 2 Mono), [2] gray source plane
// (rbpp == 1 -> 0x1433F7830 gray eval, else 0x1433F7970 RGB eval), [3] alpha_threshold_en.
//                                [4] alpha-only source plane (rbpp == 0 -> 0x143491D50, RGB = sub_color).
// Ink byte (TileOp::flags): [0] draw_black, [1] draw_white, [2] tone_flag_78, [3] tone_flag_88,
//                           [4] use_main, [5] use_sub (informational; colors are already resolved).
// `opacity` is the layer opacity (0..256) that CSP folds into the alpha eval; the following Blend then
// runs at opacity 256 ((a * 256) >> 8 == a). x / 255 == (x * 0x80808081) >> 39 for every x < 2^32.
// Returns the tinted straight-BGRA source; alpha 0 means "CSP skips this pixel" (Blend no-op).
GP_INLINE GP_U32 gp_colorize_pixel(
    GP_U32 src_px,
    GP_U32 mode_bits,
    GP_U32 ink_bits,
    GP_U32 color_thr,
    GP_U32 opacity,
    GP_U32 alpha_thr,
    GP_U32 main_bgra,
    GP_U32 sub_bgra
) {
    GP_U32 sb = 0u, sg = 0u, sr = 0u, a = 0u;
    gp_unpack_bgra(src_px, sb, sg, sr, a);
    if (a == 0u) return src_px & 0x00FFFFFFu;

    GP_U32 tone      = mode_bits & 3u;
    GP_BOOL src_gray = ((mode_bits >> 2) & 1u) != 0u;
    GP_BOOL athr_en  = ((mode_bits >> 3) & 1u) != 0u;

    // PR 1E: 8-bit alpha-only source plane (Mono rbpp 0) -> CSP 0x143491D50 (ref_alpha_only_to_rgb): the
    // packed RGB is ignored, RGB = sub_color, eff = (raw * opacity) >> 8, optional alpha threshold. No tint.
    if (((mode_bits >> 4) & 1u) != 0u) {
        a = (a * opacity) >> 8;
        if (athr_en) a = (alpha_thr <= a) ? 255u : 0u;
        if (a == 0u) return 0u;
        return (sub_bgra & 0x00FFFFFFu) | (a << 24);
    }
    GP_U32 db  = ink_bits & 1u;
    GP_U32 dw  = (ink_bits >> 1) & 1u;
    GP_U32 f78 = (ink_bits >> 2) & 1u;
    GP_U32 f88 = (ink_bits >> 3) & 1u;
    GP_BOOL single_ink = (f78 == 0u) && (db != dw);

    GP_U32 lum = 255u;
    if (src_gray) {
        // 0x1433F7830 (ref_layer_color_gray_eval): lum_inout = gray plane value
        lum = sr;
        if (tone == 2u) {
            if (f88 != 0u) {
                GP_U32 ta = (opacity * a) >> 8;
                a = (alpha_thr <= ta) ? 255u : 0u;
            } else {
                GP_U32 ta = (alpha_thr <= a) ? 255u : 0u;
                a = (ta * opacity) >> 8;
            }
            if (a == 0u) {
                lum = 255u;
            } else if (single_ink) {
                if (db == 0u) lum = 255u;
                else if (dw == 0u) lum = 0u;
            } else {
                GP_U32 orig = lum;
                lum = (color_thr <= orig) ? 255u : 0u;
                if (db == 0u) {
                    if (color_thr > orig) { a = 0u; lum = 255u; }
                } else if (dw == 0u) {
                    if (color_thr <= orig) { a = 0u; lum = 255u; }
                }
            }
        } else {
            a = (opacity * a) >> 8;
            if (a == 0u) {
                lum = 255u;
            } else if (single_ink) {
                if (db == 0u) lum = 255u;
                else if (dw == 0u) lum = 0u;
            } else if (db == 0u) {
                a = (a * lum) / 255u;
                lum = 255u;
            } else if (dw == 0u) {
                a = (a * (255u - lum)) / 255u;
                lum = 0u;
            }
        }
    } else {
        // 0x1433F7970 (ref_layer_color_rgb_eval): lum_out starts at 255 (caller init)
        if (tone == 2u) {
            if (f88 != 0u) {
                GP_U32 ta = (opacity * a) >> 8;
                a = (alpha_thr <= ta) ? 255u : 0u;
            } else {
                GP_U32 ta = (alpha_thr <= a) ? 255u : 0u;
                a = (ta * opacity) >> 8;
            }
            if (a == 0u) {
                lum = 255u;
            } else if (single_ink) {
                a = 255u;
                lum = (db != 0u) ? 0u : 255u;
            } else {
                GP_U32 l = gp_lum_bt601_csp(sr, sg, sb);
                lum = (color_thr <= l) ? 255u : 0u;
                if (db == 0u) {
                    if (color_thr > l) { a = 0u; lum = 255u; }
                } else if (dw == 0u) {
                    if (color_thr <= l) { a = 0u; lum = 255u; }
                }
            }
        } else {
            a = (opacity * a) >> 8;
            if (tone == 1u) {
                if (a == 0u) {
                    lum = 255u;
                } else if (single_ink) {
                    if (db == 0u) lum = 255u;
                    else if (dw == 0u) lum = 0u;
                } else {
                    GP_U32 l = gp_lum_bt601_csp(sr, sg, sb);
                    lum = l;
                    if (db == 0u) {
                        a = (l * a) / 255u;
                        lum = 255u;
                    } else if (dw == 0u) {
                        a = ((255u - l) * a) / 255u;
                        lum = 0u;
                    }
                }
            } else {
                lum = gp_lum_bt601_csp(sr, sg, sb);
            }
        }
    }
    if (athr_en) {
        a = (alpha_thr <= a) ? 255u : 0u;
    }
    if (a == 0u) return 0u;

    // ref_tint_from_lum: lum 0 -> sub (Layer Color), lum 255 -> main (Sub Color), else exact Q15 lerp.
    GP_U32 mb = main_bgra & 0xFFu, mg = (main_bgra >> 8) & 0xFFu, mr = (main_bgra >> 16) & 0xFFu;
    GP_U32 ub = sub_bgra & 0xFFu,  ug = (sub_bgra >> 8) & 0xFFu,  ur = (sub_bgra >> 16) & 0xFFu;
    GP_U32 ob = ub, og = ug, or_ = ur;
    if (lum >= 255u) {
        ob = mb; og = mg; or_ = mr;
    } else if (lum != 0u) {
        GP_U32 t   = ((lum * 0x101u) + 1u) >> 1;
        GP_U32 inv = 0x8000u - t;
        or_ = (t * mr + inv * ur + 0x4000u) >> 15;
        og  = (t * mg + inv * ug + 0x4000u) >> 15;
        ob  = (t * mb + inv * ub + 0x4000u) >> 15;
    }
    return gp_pack_bgra(ob, og, or_, a);
}

// ============================================================================
// PR 2A: OpCode::Adjust (1D per-channel RGB / Luma tonal-correction LUTs), straight alpha (I-ALPHA).
// ============================================================================
//
// Gate G4 (CLIPStudioPaint.exe 5.2.1.0): a tonal correction layer is PropID 0x21 kind 0x0D with
// cb20 0x1424B6580. It renders correction(acc) into the layer's own render target (0x1424B6370 ->
// boost::function span kernels: they write RGB only where src_a > 0 and never write alpha, so the
// target keeps its opaque default fill), then CompositeSingleLayer_region (0x1425AF852) forces the
// "preserve alpha" flag to 1 for kind 0x0D, i.e. PWBlockRender::Init (0x14348DAA0) composite_alpha
// = 0: the corrected image is blended like a raster layer (opacity, blend mode, masks) with
// comp_a = 0 (I-ADJ-COMPA). The VM reproduces that as src = (LUT(acc.rgb), 255) -> masks -> Blend.

// LUT kinds carried in TileOp::blend for OpCode::Adjust (gp::LutKind mirrors these values).
#ifdef GP_HLSL
static const uint GP_LUT_KIND_RGB1D = 1u;
static const uint GP_LUT_KIND_LUMA  = 2u;
#else
static constexpr GP_U32 GP_LUT_KIND_RGB1D = 1u;
static constexpr GP_U32 GP_LUT_KIND_LUMA  = 2u;
#endif

// Exact integer form of the CSP luminance span (e.g. 0x142533780): 0x1421B2F80 * 255.0, then
// `+ 0.50000001` and cvttsd2si, i.e. round-half-up of S / 1e6 with S = r*298912 + g*586611 + b*114478.
// Exhaustively verified against the SSE2 double codegen over all 256^3 inputs (T9).
GP_INLINE GP_U32 gp_lum_bt601_round_csp(GP_U32 r, GP_U32 g, GP_U32 b) {
    GP_U32 s = r * 298912u + g * 586611u + b * 114478u;
    return (s + 500000u) / 1000000u;
}

// Luma LUT index of a straight BGRA pixel. luma_fn: 0 = truncating (gp_lum_bt601_csp), 1 = rounding.
GP_INLINE GP_U32 gp_adjust_luma_index(GP_U32 px, GP_U32 luma_fn) {
    GP_U32 b = px & 0xFFu;
    GP_U32 g = (px >> 8) & 0xFFu;
    GP_U32 r = (px >> 16) & 0xFFu;
    GP_U32 l = (luma_fn == 1u) ? gp_lum_bt601_round_csp(r, g, b) : gp_lum_bt601_csp(r, g, b);
    return GP_MIN(l, 255u);
}

// Corrected source pixel from the fetched LUT entries (each entry packed B | G<<8 | R<<16).
//   RGB 1D: ent_b = LUT[b], ent_g = LUT[g], ent_r = LUT[r] -> (LUT[b].B, LUT[g].G, LUT[r].R)
//   Luma  : ent_l = LUT[luma(acc)]                         -> LUT[l].BGR
// Alpha is always 255 (CSP's correction target is opaque; Blend with comp_a = 0 keeps da).
GP_INLINE GP_U32 gp_adjust_apply(GP_U32 kind, GP_U32 ent_b, GP_U32 ent_g, GP_U32 ent_r, GP_U32 ent_l) {
    if (kind == GP_LUT_KIND_LUMA) {
        return (ent_l & 0x00FFFFFFu) | 0xFF000000u;
    }
    return gp_pack_bgra(ent_b & 0xFFu, (ent_g >> 8) & 0xFFu, (ent_r >> 16) & 0xFFu, 255u);
}

// ============================================================================
// PR 2B: exact clamped tetrahedral 3D LUTs (3D-coupled tonal corrections + Color Profile Proofing).
// ============================================================================
//
// Gate G5 C4: CSP's probes (correction kernel 0x1424B6370, PWColorTranslation::Convert 0x141BAEE30)
// take 8-bit integer RGB, so every grid node must be an integer: (N - 1) | 255 -> N in {18, 52}
// (step 15 / step 5). Nodes are packed B | G<<8 | R<<16 (CSP's own 8-bit outputs, no node quantization),
// node (ir, ig, ib) at index (ir * N + ig) * N + ib.
//
// I-LUT-CLAMP (T-A7): per axis i = min((x * (N - 1)) / 255, N - 2), f = x * (N - 1) - i * 255 (0..255),
// so the highest node read is i + 1 <= N - 1 for every x in 0..255 (x == 255 -> i = N - 2, f = 255).
// Weights are integers summing to 255; each channel = (sum(w_k * node_k) + 127) / 255 (exact at nodes).

#ifdef GP_HLSL
static const uint GP_LUT_KIND_3D18 = 3u;
static const uint GP_LUT_KIND_3D52 = 4u;
static const uint GP_LUT3D_ATLAS_W = 4096u; // atlas texel (x, y) = (word & 4095, word >> 12)
static const uint GP_LUT3D_SLOT_ROWS = 35u; // ceil(52^3 / 4096) rows per slot
#else
static constexpr GP_U32 GP_LUT_KIND_3D18 = 3u;
static constexpr GP_U32 GP_LUT_KIND_3D52 = 4u;
static constexpr GP_U32 GP_LUT3D_ATLAS_W = 4096u;
static constexpr GP_U32 GP_LUT3D_SLOT_ROWS = 35u;
#endif

GP_INLINE GP_U32 gp_lut3d_n_of_kind(GP_U32 kind) {
    return (kind == GP_LUT_KIND_3D52) ? 52u : 18u;
}

GP_INLINE void gp_lut3d_axis(GP_U32 x, GP_U32 n, GP_OUT(GP_U32) i, GP_OUT(GP_U32) f) {
    GP_U32 s = (x & 0xFFu) * (n - 1u);
    i = GP_MIN(s / 255u, n - 2u);
    f = s - i * 255u;
}

// Tetrahedron holding straight BGRA pixel `px` (alpha ignored): base node index `i0` (relative to the LUT
// base), node strides of the two leading axes `s1`, `s2` (descending fraction order; ties broken
// identically on CPU and GPU) and the ordered fractions f1 >= f2 >= f3 (0..255).
GP_INLINE void gp_lut3d_cell(GP_U32 px, GP_U32 n, GP_OUT(GP_U32) i0, GP_OUT(GP_U32) s1, GP_OUT(GP_U32) s2,
                             GP_OUT(GP_U32) f1, GP_OUT(GP_U32) f2, GP_OUT(GP_U32) f3) {
    GP_U32 ib = 0u, ig = 0u, ir = 0u, fb = 0u, fg = 0u, fr = 0u;
    gp_lut3d_axis(px & 0xFFu, n, ib, fb);
    gp_lut3d_axis((px >> 8) & 0xFFu, n, ig, fg);
    gp_lut3d_axis((px >> 16) & 0xFFu, n, ir, fr);
    GP_U32 sr = n * n;
    i0 = (ir * n + ig) * n + ib;
    if (fr >= fg) {
        if (fg >= fb)      { s1 = sr; s2 = n;  f1 = fr; f2 = fg; f3 = fb; }
        else if (fr >= fb) { s1 = sr; s2 = 1u; f1 = fr; f2 = fb; f3 = fg; }
        else               { s1 = 1u; s2 = sr; f1 = fb; f2 = fr; f3 = fg; }
    } else {
        if (fr >= fb)      { s1 = n;  s2 = sr; f1 = fg; f2 = fr; f3 = fb; }
        else if (fg >= fb) { s1 = n;  s2 = 1u; f1 = fg; f2 = fb; f3 = fr; }
        else               { s1 = 1u; s2 = n;  f1 = fb; f2 = fg; f3 = fr; }
    }
}

// Vertex k (0..3) of the tetrahedron: node index and integer weight (the four weights sum to 255).
// Highest index i0 + n*n + n + 1 <= (n - 1) * (n*n + n + 1) = n^3 - 1 (I-LUT-CLAMP).
GP_INLINE GP_U32 gp_lut3d_vidx(GP_U32 k, GP_U32 n, GP_U32 i0, GP_U32 s1, GP_U32 s2) {
    if (k == 0u) return i0;
    if (k == 1u) return i0 + s1;
    if (k == 2u) return i0 + s1 + s2;
    return i0 + n * n + n + 1u;
}
GP_INLINE GP_U32 gp_lut3d_vweight(GP_U32 k, GP_U32 f1, GP_U32 f2, GP_U32 f3) {
    if (k == 0u) return 255u - f1;
    if (k == 1u) return f1 - f2;
    if (k == 2u) return f2 - f3;
    return f3;
}

// Accumulate one weighted node (packed B | G<<8 | R<<16), then round: channel = (sum + 127) / 255.
GP_INLINE void gp_lut3d_accum(GP_INOUT(GP_U32) sb, GP_INOUT(GP_U32) sg, GP_INOUT(GP_U32) sr, GP_U32 node, GP_U32 w) {
    sb += w * (node & 0xFFu);
    sg += w * ((node >> 8) & 0xFFu);
    sr += w * ((node >> 16) & 0xFFu);
}
GP_INLINE GP_U32 gp_lut3d_finish(GP_U32 sb, GP_U32 sg, GP_U32 sr) {
    return gp_pack_bgra((sb + 127u) / 255u, (sg + 127u) / 255u, (sr + 127u) / 255u, 255u);
}

// Composite one straight-alpha source pixel onto destination pixel `dst_px`
// using exact CSP 5.2.1.0 opacity, primary+secondary masks, and blend mode.
GP_INLINE GP_U32 gp_blend_pixel(
    GP_U32 dst_px,
    GP_U32 src_px,
    GP_U32 blend_mode,
    GP_U32 opacity,
    GP_U32 mk1,
    GP_U32 mk2,
    GP_U32 comp_a
) {
    GP_U32 sb = 0u, sg = 0u, sr = 0u, raw_sa = 0u;
    gp_unpack_bgra(src_px, sb, sg, sr, raw_sa);
    GP_U32 out_px = dst_px;
    if (blend_mode == 30u) {
        out_px = gp_blend_mode30_pixel(dst_px, src_px, sb, sg, sr, raw_sa, opacity, mk1, mk2, comp_a);
    } else {
        out_px = gp_blend_non30_pixel(dst_px, sb, sg, sr, raw_sa, blend_mode, opacity, mk1, mk2, comp_a);
    }
    return out_px;
}
