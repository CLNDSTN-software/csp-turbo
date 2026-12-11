#include "pw_block_render.hpp"
#include "turbo_luts.hpp"

#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace csp_turbo {

TurboLuts g_luts{};
static bool g_luts_ready = false;

void init_turbo_luts() {
    if (g_luts_ready) return;

    for (uint32_t sa = 0; sa < 256; ++sa) {
        const uint32_t t_base = (sa * 257u + 1u) >> 1; // 0..32768
        g_luts.t_q15[sa] = static_cast<uint16_t>(t_base > 32767u ? 32767u : t_base);

        for (uint32_t da = 0; da < 256; ++da) {
            if (sa == 0) {
                g_luts.normal_out_a[sa][da]   = static_cast<uint8_t>(da);
                g_luts.normal_blend_t[sa][da] = 0;
            } else if (sa == 255) {
                g_luts.normal_out_a[sa][da]   = 255;
                g_luts.normal_blend_t[sa][da] = 32767;
            } else if (da == 0) {
                g_luts.normal_out_a[sa][da]   = static_cast<uint8_t>(sa);
                g_luts.normal_blend_t[sa][da] = 32767;
            } else if (da == 255) {
                g_luts.normal_out_a[sa][da]   = 255;
                g_luts.normal_blend_t[sa][da] = static_cast<uint16_t>(t_base);
            } else {
                const uint32_t t255  = t_base * 255u;
                const uint32_t out_a = ((32768u - t_base) * da + t255) >> 15;
                uint32_t t = t255 / out_a;
                if (t > 32767u) t = 32767u; // also fixes CSP's (sa=1,da=1) t=32895 unsigned underflow glitch
                g_luts.normal_out_a[sa][da]   = static_cast<uint8_t>(out_a);
                g_luts.normal_blend_t[sa][da] = static_cast<uint16_t>(t);
            }

            const uint32_t m_oa = da + ((255u - da) * sa + 127u) / 255u;
            g_luts.mult_out_a[sa][da] = static_cast<uint8_t>(m_oa);

            if (m_oa == 0) {
                g_luts.tpl_w_sa[sa][da] = 0;
                g_luts.tpl_w_da[sa][da] = 0;
            } else {
                uint32_t w1 = (sa << 15) / m_oa;
                uint32_t w2 = (da << 15) / m_oa;
                if (w1 > 32767u) w1 = 32767u;
                if (w2 > 32767u) w2 = 32767u;
                g_luts.tpl_w_sa[sa][da] = static_cast<uint16_t>(w1);
                g_luts.tpl_w_da[sa][da] = static_cast<uint16_t>(w2);
            }
        }

        if (sa > 0) {
            const int64_t d = static_cast<int64_t>(sa) * 65025LL;
            g_luts.mult_denom[sa]     = d;
            g_luts.mult_half[sa]      = d >> 1;
            g_luts.mult_half_d[sa]    = static_cast<double>(d >> 1);
            // Round up by 1 ULP so exact multiples of denom never fall below k by 1e-15 on truncation!
            g_luts.mult_inv_denom[sa] = std::nextafter(1.0 / static_cast<double>(d), 1.0);
        } else {
            g_luts.mult_denom[0]      = 1;
            g_luts.mult_half[0]       = 0;
            g_luts.mult_half_d[0]     = 0.0;
            g_luts.mult_inv_denom[0]  = 0.0;
        }
    }
    g_luts_ready = true;
}

// Pure-vector broadcast of 8 uint16 weights t8[0..7] into two __m256i registers:
//   t_lo = [t0,t0,t0,0, t1,t1,t1,0 | t2,t2,t2,0, t3,t3,t3,0]
//   t_hi = [t4,t4,t4,0, t5,t5,t5,0 | t6,t6,t6,0, t7,t7,t7,0]
// Zero GPR->XMM scalar insert stalls!
static __forceinline void avx2_lerp_8px_preserve_x(
    const uint8_t* __restrict sp,
    uint8_t* __restrict dp,
    const __m128i t8_vec
) {
    const __m256i s_bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp));
    const __m256i d_bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));

    const __m256i s_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(s_bytes));
    const __m256i d_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(d_bytes));
    const __m256i s_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(s_bytes, 1));
    const __m256i d_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(d_bytes, 1));

    // Broadcast t8_vec into both 128-bit lanes, then vpshufb picks:
    // lane0 -> [t0,t0,t0,0, t1,t1,t1,0], lane1 -> [t2,t2,t2,0, t3,t3,t3,0]
    const __m256i t_dup = _mm256_broadcastsi128_si256(t8_vec);
    const __m256i shuf_lo = _mm256_setr_epi8(
        0, 1, 0, 1, 0, 1, -1, -1,  2, 3, 2, 3, 2, 3, -1, -1,
        4, 5, 4, 5, 4, 5, -1, -1,  6, 7, 6, 7, 6, 7, -1, -1
    );
    const __m256i shuf_hi = _mm256_setr_epi8(
         8,  9,  8,  9,  8,  9, -1, -1, 10, 11, 10, 11, 10, 11, -1, -1,
        12, 13, 12, 13, 12, 13, -1, -1, 14, 15, 14, 15, 14, 15, -1, -1
    );

    const __m256i t_lo = _mm256_shuffle_epi8(t_dup, shuf_lo);
    const __m256i t_hi = _mm256_shuffle_epi8(t_dup, shuf_hi);

    const __m256i out_lo = _mm256_add_epi16(d_lo, _mm256_mulhrs_epi16(_mm256_sub_epi16(s_lo, d_lo), t_lo));
    const __m256i out_hi = _mm256_add_epi16(d_hi, _mm256_mulhrs_epi16(_mm256_sub_epi16(s_hi, d_hi), t_hi));

    const __m256i packed = _mm256_packus_epi16(out_lo, out_hi);
    const __m256i fixed  = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp), fixed);
}

// Compute 8 Q15 weights directly in SSE2 for opaque destination (da == 255 or comp_a == 0):
//   t_q15 = min(((sa * 257) + 1) >> 1, 32767)
static __forceinline __m128i sse_t_q15_from_8u8(const __m128i sa8_u8) {
    const __m128i sa16  = _mm_cvtepu8_epi16(sa8_u8);
    // (sa * 257 + 1) >> 1; saturating adds_epu16 prevents 65535+1 wrapping to 0 and yields 65535>>1 = 32767 for sa=255!
    const __m128i prod  = _mm_add_epi16(_mm_slli_epi16(sa16, 8), sa16);
    return _mm_srli_epi16(_mm_adds_epu16(prod, _mm_set1_epi16(1)), 1);
}

// Compute 16 Q15 weights directly in AVX2 from 16 uint16 effective alpha values (0..255)
static __forceinline __m256i avx2_t_q15_from_16u16(const __m256i sa16) {
    const __m256i prod = _mm256_add_epi16(_mm256_slli_epi16(sa16, 8), sa16);
    return _mm256_srli_epi16(_mm256_adds_epu16(prod, _mm256_set1_epi16(1)), 1);
}

// Exact scalar single-pixel Normal RGB helper using precomputed LUTs (for 0..7 unaligned tails)
static __forceinline void scalar_normal_rgb_px(
    const uint8_t* sp,
    uint8_t* dp,
    uint32_t sa,
    uint8_t* da_ptr,
    int32_t comp_a
) {
    if (sa == 0) return;
    if (sa >= 255u) {
        if (comp_a) *da_ptr = 255;
        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        return;
    }
    const uint32_t da = *da_ptr;
    if (da == 0) {
        if (comp_a) {
            *da_ptr = static_cast<uint8_t>(sa);
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        }
        return;
    }
    uint32_t t;
    if (comp_a) {
        *da_ptr = g_luts.normal_out_a[sa][da];
        t       = g_luts.normal_blend_t[sa][da];
    } else {
        t = g_luts.t_q15[sa];
    }
    const uint32_t inv = 32768u - t;
    dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv + 16384u) >> 15);
    dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv + 16384u) >> 15);
    dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv + 16384u) >> 15);
}

// AVX2 + LUT replacement for 0x143402B10 / 0x143402070 (Normal RGB 100% opacity, composite_alpha = 1, arbitrary width)
void avx2_normal_rgb_100_alpha1(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int64_t groups = br->width >> 3;
    const int32_t tail_x = static_cast<int32_t>(groups << 3);
    const __m256i all_ff = _mm256_set1_epi8(-1);
    const __m256i zero_v = _mm256_setzero_si256();

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        if (y + 1 < br->height) {
            _mm_prefetch(reinterpret_cast<const char*>(src_a_row + br->src_alpha_stride), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(dst_a_row + br->dst_alpha_stride), _MM_HINT_T0);
        }
        int64_t g = 0;
        while (g < groups) {
            // v3.5.44: 64-pixel transparent fast-skip (2x faster on sparse animation lineart/shadow/cel tiles!)
            while (g + 8 <= groups) {
                const __m256i sa0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8));
                const __m256i sa1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8 + 32));
                const __m256i sa_or = _mm256_or_si256(sa0, sa1);
                if (!_mm256_testz_si256(sa_or, sa_or)) break;
                g += 8;
            }
            if (g >= groups) break;
            // 32-pixel AVX2 super-chunk fast paths (4x faster on animation cels & opaque frames!)
            if (g + 4 <= groups) {
                const __m256i sa32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8));
                if (_mm256_testz_si256(sa32, sa32)) {
                    g += 4;
                    continue;
                }
                const __m256i da32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_a_row + g * 8));
                if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, all_ff)) == -1 ||
                    _mm256_testz_si256(da32, da32)) {
                    const uint8_t* sp0 = src_rgb_row + g * 32;
                    uint8_t*       dp0 = dst_rgb_row + g * 32;
                    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 0));
                    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 32));
                    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 64));
                    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 96));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 0),  v0);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 32), v1);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 64), v2);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 96), v3);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_a_row + g * 8), sa32);
                    g += 4;
                    continue;
                }
                // v3.5.7: 32-pixel opaque-destination super-chunk fast path (layers over Paper / opaque base!)
                // Zero dst_alpha writes, zero memcpy, zero LUT lookups, and skips empty 8px sub-chunks!
                if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(da32, all_ff)) == -1) {
                    const uint32_t nz_mask = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, zero_v)));
                    const uint8_t* sp0 = src_rgb_row + g * 32;
                    uint8_t*       dp0 = dst_rgb_row + g * 32;
                    if (nz_mask & 0x0000FFFFu) {
                        const __m256i t_lo = avx2_t_q15_from_16u16(_mm256_cvtepu8_epi16(_mm256_castsi256_si128(sa32)));
                        if (nz_mask & 0x000000FFu) avx2_lerp_8px_preserve_x(sp0 +  0, dp0 +  0, _mm256_castsi256_si128(t_lo));
                        if (nz_mask & 0x0000FF00u) avx2_lerp_8px_preserve_x(sp0 + 32, dp0 + 32, _mm256_extracti128_si256(t_lo, 1));
                    }
                    if (nz_mask & 0xFFFF0000u) {
                        const __m256i t_hi = avx2_t_q15_from_16u16(_mm256_cvtepu8_epi16(_mm256_extracti128_si256(sa32, 1)));
                        if (nz_mask & 0x00FF0000u) avx2_lerp_8px_preserve_x(sp0 + 64, dp0 + 64, _mm256_castsi256_si128(t_hi));
                        if (nz_mask & 0xFF000000u) avx2_lerp_8px_preserve_x(sp0 + 96, dp0 + 96, _mm256_extracti128_si256(t_hi, 1));
                    }
                    g += 4;
                    continue;
                }
            }

            const int64_t g_end = (g + 4 <= groups) ? (g + 4) : groups;
            for (; g < g_end; ++g) {
                uint64_t sa8 = 0;
                std::memcpy(&sa8, src_a_row + g * 8, 8);
                if (sa8 == 0) continue;

                uint64_t da8 = 0;
                std::memcpy(&da8, dst_a_row + g * 8, 8);

                const uint8_t* sp = src_rgb_row + g * 32;
                uint8_t*       dp = dst_rgb_row + g * 32;

                if (da8 == 0 || sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp), v);
                    std::memcpy(dst_a_row + g * 8, &sa8, 8);
                    continue;
                }

                if (da8 == 0xFFFFFFFFFFFFFFFFULL) {
                    // Zero-LUT pure SIMD opaque-destination fast path!
                    const __m128i sa_v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a_row + g * 8));
                    const __m128i t8_v = sse_t_q15_from_8u8(sa_v);
                    avx2_lerp_8px_preserve_x(sp, dp, t8_v);
                } else {
                    alignas(16) uint16_t t8[8];
                    const uint8_t* sa_p = src_a_row + g * 8;
                    uint8_t*       da_p = dst_a_row + g * 8;
                    for (int i = 0; i < 8; ++i) {
                        const uint32_t sa = sa_p[i];
                        if (sa == 0u) {
                            t8[i] = 0u;
                        } else if (sa == 255u) {
                            da_p[i] = 255u;
                            t8[i]   = 32767u;
                        } else {
                            const uint32_t da = da_p[i];
                            if (da == 0u) {
                                da_p[i] = static_cast<uint8_t>(sa);
                                t8[i]   = 32767u;
                            } else if (da == 255u) {
                                t8[i]   = g_luts.t_q15[sa];
                            } else {
                                da_p[i] = g_luts.normal_out_a[sa][da];
                                t8[i]   = g_luts.normal_blend_t[sa][da];
                            }
                        }
                    }
                    avx2_lerp_8px_preserve_x(sp, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(t8)));
                }
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            scalar_normal_rgb_px(src_rgb_row + x * 4, dst_rgb_row + x * 4, src_a_row[x], dst_a_row + x, 1);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// AVX2 + LUT replacement for 0x143402860 / 0x143402070 (Normal RGB 100% opacity, composite_alpha = 0, arbitrary width)
void avx2_normal_rgb_100_alpha0(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int64_t groups = br->width >> 3;
    const int32_t tail_x = static_cast<int32_t>(groups << 3);
    const __m256i all_ff = _mm256_set1_epi8(-1);
    const __m256i zero_v = _mm256_setzero_si256();

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        int64_t g = 0;
        while (g < groups) {
            if (g + 4 <= groups) {
                const __m256i sa32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8));
                if (_mm256_testz_si256(sa32, sa32)) {
                    g += 4;
                    continue;
                }
                const __m256i da32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_a_row + g * 8));
                if (_mm256_testz_si256(da32, da32)) {
                    g += 4;
                    continue;
                }
                if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, all_ff)) == -1 &&
                    _mm256_movemask_epi8(_mm256_cmpeq_epi8(da32, zero_v)) == 0) {
                    const uint8_t* sp0 = src_rgb_row + g * 32;
                    uint8_t*       dp0 = dst_rgb_row + g * 32;
                    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 0));
                    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 32));
                    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 64));
                    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0 + 96));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 0),  v0);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 32), v1);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 64), v2);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0 + 96), v3);
                    g += 4;
                    continue;
                }
            }

            const int64_t g_end = (g + 4 <= groups) ? (g + 4) : groups;
            for (; g < g_end; ++g) {
                uint64_t sa8 = 0, da8 = 0;
                std::memcpy(&sa8, src_a_row + g * 8, 8);
                if (sa8 == 0) continue;
                std::memcpy(&da8, dst_a_row + g * 8, 8);
                if (da8 == 0) continue;

                const uint8_t* sp = src_rgb_row + g * 32;
                uint8_t*       dp = dst_rgb_row + g * 32;

                if (sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp), v);
                    continue;
                }

                const __m128i sa_v  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a_row + g * 8));
                const __m128i da_v  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(dst_a_row + g * 8));
                const __m128i da16  = _mm_cvtepu8_epi16(da_v);
                const __m128i nz    = _mm_cmpgt_epi16(da16, _mm_setzero_si128());
                const __m128i t8_v  = _mm_and_si128(sse_t_q15_from_8u8(sa_v), nz);
                avx2_lerp_8px_preserve_x(sp, dp, t8_v);
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            scalar_normal_rgb_px(src_rgb_row + x * 4, dst_rgb_row + x * 4, src_a_row[x], dst_a_row + x, 0);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// AVX2 + LUT replacement for 0x143402290 / 0x143402070 (Normal RGB opacity < 100%, arbitrary width)
void avx2_normal_rgb_opacity(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int64_t groups = br->width >> 3;
    const int32_t tail_x = static_cast<int32_t>(groups << 3);

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const __m128i  v_op        = _mm_set1_epi16(static_cast<short>(opacity));
    const uint32_t eff_255     = (255u * opacity) >> 8;
    const __m128i  t_const_ff  = _mm_set1_epi16(static_cast<short>(g_luts.t_q15[eff_255]));
    const __m256i  v_op256     = _mm256_set1_epi16(static_cast<short>(opacity));
    const __m256i  mask_bgr    = _mm256_set1_epi32(0x00FFFFFF);
    const __m256i  mask_x      = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

    auto copy_8px_preserve_x = [&](const uint8_t* sp0, uint8_t* dp0) noexcept {
        const __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp0));
        const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp0));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp0),
                            _mm256_or_si256(_mm256_and_si256(s, mask_bgr), _mm256_and_si256(d, mask_x)));
    };

    for (int32_t y = 0; y < br->height; ++y) {
        int64_t g = 0;
        while (g < groups) {
            // 32-pixel AVX2 super-chunk fast paths (eliminates empty cel tiles & empty dst in ~2 cycles!)
            if (g + 4 <= groups) {
                const __m256i sa32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8));
                if (_mm256_testz_si256(sa32, sa32)) {
                    g += 4;
                    continue;
                }
                const __m256i da32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_a_row + g * 8));
                if (_mm256_testz_si256(da32, da32)) {
                    if (comp_a) {
                        // Empty destination: direct AVX2 BGR copy (preserving X byte!) + scaled alpha!
                        const __m256i zero_v = _mm256_setzero_si256();
                        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, zero_v)) == 0) {
                            const uint8_t* sp0 = src_rgb_row + g * 32;
                            uint8_t*       dp0 = dst_rgb_row + g * 32;
                            copy_8px_preserve_x(sp0 +  0, dp0 +  0);
                            copy_8px_preserve_x(sp0 + 32, dp0 + 32);
                            copy_8px_preserve_x(sp0 + 64, dp0 + 64);
                            copy_8px_preserve_x(sp0 + 96, dp0 + 96);
                            const __m256i lo16 = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_cvtepu8_epi16(_mm256_castsi256_si128(sa32)), v_op256), 8);
                            const __m256i hi16 = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_cvtepu8_epi16(_mm256_extracti128_si256(sa32, 1)), v_op256), 8);
                            const __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(lo16, hi16), _MM_SHUFFLE(3, 1, 2, 0));
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_a_row + g * 8), packed);
                            g += 4;
                            continue;
                        }
                    } else {
                        // comp_a == 0 and da == 0 -> all 32 pixels are no-ops!
                        g += 4;
                        continue;
                    }
                } else if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(da32, _mm256_set1_epi8(-1))) == -1) {
                    // v3.5.7: 32-pixel opaque-destination super-chunk fast path (opacity < 100% over Paper/opaque base!)
                    const uint8_t* sp0 = src_rgb_row + g * 32;
                    uint8_t*       dp0 = dst_rgb_row + g * 32;
                    if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, _mm256_set1_epi8(-1))) == -1) {
                        avx2_lerp_8px_preserve_x(sp0 +  0, dp0 +  0, t_const_ff);
                        avx2_lerp_8px_preserve_x(sp0 + 32, dp0 + 32, t_const_ff);
                        avx2_lerp_8px_preserve_x(sp0 + 64, dp0 + 64, t_const_ff);
                        avx2_lerp_8px_preserve_x(sp0 + 96, dp0 + 96, t_const_ff);
                    } else {
                        const uint32_t nz_mask = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, _mm256_setzero_si256())));
                        if (nz_mask & 0x0000FFFFu) {
                            const __m256i eff_lo = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_cvtepu8_epi16(_mm256_castsi256_si128(sa32)), v_op256), 8);
                            const __m256i t_lo   = avx2_t_q15_from_16u16(eff_lo);
                            if (nz_mask & 0x000000FFu) avx2_lerp_8px_preserve_x(sp0 +  0, dp0 +  0, _mm256_castsi256_si128(t_lo));
                            if (nz_mask & 0x0000FF00u) avx2_lerp_8px_preserve_x(sp0 + 32, dp0 + 32, _mm256_extracti128_si256(t_lo, 1));
                        }
                        if (nz_mask & 0xFFFF0000u) {
                            const __m256i eff_hi = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_cvtepu8_epi16(_mm256_extracti128_si256(sa32, 1)), v_op256), 8);
                            const __m256i t_hi   = avx2_t_q15_from_16u16(eff_hi);
                            if (nz_mask & 0x00FF0000u) avx2_lerp_8px_preserve_x(sp0 + 64, dp0 + 64, _mm256_castsi256_si128(t_hi));
                            if (nz_mask & 0xFF000000u) avx2_lerp_8px_preserve_x(sp0 + 96, dp0 + 96, _mm256_extracti128_si256(t_hi, 1));
                        }
                    }
                    g += 4;
                    continue;
                }
            }

            const int64_t g_end = (g + 4 <= groups) ? (g + 4) : groups;
            for (; g < g_end; ++g) {
                uint64_t sa8 = 0;
                std::memcpy(&sa8, src_a_row + g * 8, 8);
                if (sa8 == 0) continue;

                const uint8_t* sp   = src_rgb_row + g * 32;
                uint8_t*       dp   = dst_rgb_row + g * 32;
                const uint8_t* sa_p = src_a_row + g * 8;
                uint8_t*       da_p = dst_a_row + g * 8;

                uint64_t da8 = 0;
                std::memcpy(&da8, da_p, 8);

                if (da8 == 0xFFFFFFFFFFFFFFFFULL) {
                    if (sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                        // Opaque src over opaque dst at opacity < 100%: constant Q15 weight!
                        avx2_lerp_8px_preserve_x(sp, dp, t_const_ff);
                    } else {
                        // Opaque destination: pure SIMD! (sa = (raw_sa * opacity) >> 8, t = t_q15(sa))
                        const __m128i raw16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_p)));
                        const __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                        const __m128i eff8  = _mm_packus_epi16(eff16, eff16);
                        const __m128i t8_v  = sse_t_q15_from_8u8(eff8);
                        avx2_lerp_8px_preserve_x(sp, dp, t8_v);
                    }
                    continue;
                }

                if (da8 == 0) {
                    if (!comp_a) continue;
                    // Empty destination, comp_a == 1: copy BGR (preserving X!) where sa != 0, write da = (sa * op) >> 8!
                    const __m128i sa_v  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_p));
                    const __m128i raw16 = _mm_cvtepu8_epi16(sa_v);
                    const __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                    const __m128i eff8  = _mm_packus_epi16(eff16, eff16);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(da_p), eff8);
                    if (sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                        copy_8px_preserve_x(sp, dp);
                    } else {
                        const __m128i nz16 = _mm_cmpgt_epi16(raw16, _mm_setzero_si128());
                        const __m128i t8_v = _mm_and_si128(nz16, _mm_set1_epi16(32767));
                        avx2_lerp_8px_preserve_x(sp, dp, t8_v);
                    }
                    continue;
                }

                alignas(16) uint16_t t8[8];
                if (comp_a) {
                    for (int i = 0; i < 8; ++i) {
                        const uint32_t raw_sa = sa_p[i];
                        if (raw_sa == 0) { t8[i] = 0; continue; }
                        const uint32_t sa = (raw_sa * opacity) >> 8;
                        const uint32_t da = da_p[i];
                        if (da == 0) {
                            da_p[i] = static_cast<uint8_t>(sa);
                            t8[i]   = 32767;
                        } else {
                            da_p[i] = g_luts.normal_out_a[sa][da];
                            t8[i]   = g_luts.normal_blend_t[sa][da];
                        }
                    }
                } else {
                    for (int i = 0; i < 8; ++i) {
                        const uint32_t raw_sa = sa_p[i];
                        if (raw_sa == 0) { t8[i] = 0; continue; }
                        const uint32_t sa = (raw_sa * opacity) >> 8;
                        if (sa >= 255u) t8[i] = 32767;
                        else if (da_p[i] == 0) t8[i] = 0;
                        else t8[i] = g_luts.t_q15[sa];
                    }
                }
                avx2_lerp_8px_preserve_x(sp, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(t8)));
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) continue;
            const uint32_t sa = (raw_sa * opacity) >> 8;
            scalar_normal_rgb_px(src_rgb_row + x * 4, dst_rgb_row + x * 4, sa, dst_a_row + x, comp_a);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// AVX2 + LUT replacement for 0x143402510 / 0x1434030E0 (Normal RGB masked, arbitrary width)
void avx2_normal_rgb_masked(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int64_t groups = br->width >> 3;
    const int32_t tail_x = static_cast<int32_t>(groups << 3);

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const __m128i  v_op        = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i  v_inv255    = _mm_set1_epi16(static_cast<short>(0x8081)); // mulhi_epu16 >> 7 = /255 exact for 0..65025!

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0, mk8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            std::memcpy(&mk8, mask_row + g * 8, 8);
            if (mk8 == 0) continue;

            const uint8_t* sp   = src_rgb_row + g * 32;
            uint8_t*       dp   = dst_rgb_row + g * 32;
            const uint8_t* sa_p = src_a_row + g * 8;
            const uint8_t* mk_p = mask_row + g * 8;
            uint8_t*       da_p = dst_a_row + g * 8;

            uint64_t da8 = 0;
            std::memcpy(&da8, da_p, 8);

            if (da8 == 0xFFFFFFFFFFFFFFFFULL) {
                const __m128i raw16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_p)));
                const __m128i mk16  = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(mk_p)));
                const __m128i op16  = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                const __m128i prod  = _mm_mullo_epi16(op16, mk16);
                const __m128i eff16 = _mm_srli_epi16(_mm_mulhi_epu16(prod, v_inv255), 7);
                const __m128i eff8  = _mm_packus_epi16(eff16, eff16);
                const __m128i t8_v  = sse_t_q15_from_8u8(eff8);
                avx2_lerp_8px_preserve_x(sp, dp, t8_v);
                continue;
            }

            alignas(16) uint16_t t8[8];
            if (comp_a) {
                for (int i = 0; i < 8; ++i) {
                    const uint32_t raw_sa = sa_p[i];
                    const uint32_t mk     = mk_p[i];
                    if (raw_sa == 0 || mk == 0) { t8[i] = 0; continue; }
                    uint32_t sa = (raw_sa * opacity) >> 8;
                    sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
                    const uint32_t da = da_p[i];
                    if (da == 0) {
                        da_p[i] = static_cast<uint8_t>(sa);
                        t8[i]   = 32767;
                    } else {
                        da_p[i] = g_luts.normal_out_a[sa][da];
                        t8[i]   = g_luts.normal_blend_t[sa][da];
                    }
                }
            } else {
                for (int i = 0; i < 8; ++i) {
                    const uint32_t raw_sa = sa_p[i];
                    const uint32_t mk     = mk_p[i];
                    if (raw_sa == 0 || mk == 0) { t8[i] = 0; continue; }
                    uint32_t sa = (raw_sa * opacity) >> 8;
                    sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
                    if (sa >= 255u) t8[i] = 32767;
                    else if (da_p[i] == 0) t8[i] = 0;
                    else t8[i] = g_luts.t_q15[sa];
                }
            }
            avx2_lerp_8px_preserve_x(sp, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(t8)));
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            const uint32_t mk     = mask_row[x];
            if (raw_sa == 0 || mk == 0) continue;
            uint32_t sa = (raw_sa * opacity) >> 8;
            sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
            scalar_normal_rgb_px(src_rgb_row + x * 4, dst_rgb_row + x * 4, sa, dst_a_row + x, comp_a);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        mask_row    += br->mask_stride;
    }
}

// Pure AVX2 Multiply for 8 pixels when eff_da == 255 (da == 255 OR composite_alpha == 0):
// Positive-only algebraic identity (ZERO sign check, ZERO idiv, ZERO double, ZERO stack spills!):
//   For all s, d, sa in [0..255]:
//     CSP formula: res = s - ((s*65025 - ((s-255)*sa + 65025)*d)*255 + 8290687) / (255*65025)
//     Identical to: res = d - (d * (255 - s) * sa + 32512) / 65025
//   Proof: d*(255-s)*sa >= 0 ALWAYS, <= 16,581,375; (val + 32512) <= 16,613,887 < 2^24.
//   Exact division by 65025: (val * 0x81018203ULL) >> 47 (2x vpmuludq per 8 channels!).
static __forceinline __m256i avx2_mult_effda255_8ch(
    const __m128i sb8,      // 2 pixels (8 bytes) in low 64 bits
    const __m128i db8,      // 2 pixels (8 bytes) in low 64 bits
    const __m256i sa32      // [sa0,sa0,sa0,sa0, sa1,sa1,sa1,sa1]
) {
    const __m256i v_255   = _mm256_set1_epi32(255);
    const __m256i v_32512 = _mm256_set1_epi32(32512);
    const __m256i v_magic = _mm256_set1_epi32(static_cast<int32_t>(0x81018203u));

    const __m256i s32     = _mm256_cvtepu8_epi32(sb8);
    const __m256i d32     = _mm256_cvtepu8_epi32(db8);
    const __m256i inv_s   = _mm256_sub_epi32(v_255, s32);
    const __m256i num     = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_mullo_epi32(d32, inv_s), sa32), v_32512);

    const __m256i even_q  = _mm256_srli_epi64(_mm256_mul_epu32(num, v_magic), 47);
    const __m256i odd_q   = _mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(num, 32), v_magic), 47);
    const __m256i q32     = _mm256_or_si256(even_q, _mm256_slli_epi64(odd_q, 32));
    const __m256i res     = _mm256_sub_epi32(d32, q32);
    // Exact match for CSP's signed-idiv truncation-toward-zero when T < -32512 (iff res > s32):
    return _mm256_add_epi32(res, _mm256_cmpgt_epi32(res, s32));
}

static __forceinline void avx2_multiply_8px_effda255(
    const uint8_t* __restrict sp8,
    uint8_t* __restrict dp8,
    const __m128i sa8_u8,   // effective sa in 0..255 (8 bytes in low 64 bits)
    const __m128i active8   // 0xFF where pixel active, 0x00 where skipped (8 bytes in low 64 bits)
) {
    // Load all 8 pixels (32 bytes) ONCE!
    const __m256i s_all = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp8));
    const __m256i d_all = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp8));

    // Broadcast sa8_u8 -> four 8-int32 vectors via pure-vector vpshufb (ZERO stack spills!)
    const __m256i sa_dup = _mm256_broadcastsi128_si256(sa8_u8);
    const __m256i m01 = _mm256_setr_epi8(
        0,-1,-1,-1, 0,-1,-1,-1, 0,-1,-1,-1, 0,-1,-1,-1,
        1,-1,-1,-1, 1,-1,-1,-1, 1,-1,-1,-1, 1,-1,-1,-1);
    const __m256i m23 = _mm256_setr_epi8(
        2,-1,-1,-1, 2,-1,-1,-1, 2,-1,-1,-1, 2,-1,-1,-1,
        3,-1,-1,-1, 3,-1,-1,-1, 3,-1,-1,-1, 3,-1,-1,-1);
    const __m256i m45 = _mm256_setr_epi8(
        4,-1,-1,-1, 4,-1,-1,-1, 4,-1,-1,-1, 4,-1,-1,-1,
        5,-1,-1,-1, 5,-1,-1,-1, 5,-1,-1,-1, 5,-1,-1,-1);
    const __m256i m67 = _mm256_setr_epi8(
        6,-1,-1,-1, 6,-1,-1,-1, 6,-1,-1,-1, 6,-1,-1,-1,
        7,-1,-1,-1, 7,-1,-1,-1, 7,-1,-1,-1, 7,-1,-1,-1);

    const __m128i s_lo128 = _mm256_castsi256_si128(s_all);
    const __m128i s_hi128 = _mm256_extracti128_si256(s_all, 1);
    const __m128i d_lo128 = _mm256_castsi256_si128(d_all);
    const __m128i d_hi128 = _mm256_extracti128_si256(d_all, 1);

    const __m256i r01 = avx2_mult_effda255_8ch(s_lo128, d_lo128, _mm256_shuffle_epi8(sa_dup, m01));
    const __m256i r23 = avx2_mult_effda255_8ch(_mm_srli_si128(s_lo128, 8), _mm_srli_si128(d_lo128, 8), _mm256_shuffle_epi8(sa_dup, m23));
    const __m256i r45 = avx2_mult_effda255_8ch(s_hi128, d_hi128, _mm256_shuffle_epi8(sa_dup, m45));
    const __m256i r67 = avx2_mult_effda255_8ch(_mm_srli_si128(s_hi128, 8), _mm_srli_si128(d_hi128, 8), _mm256_shuffle_epi8(sa_dup, m67));

    // Pack four 8-int32 vectors back into one 32-byte __m256i (px 0..7 in order!)
    // Note: packus_epi32 interleaves 128-bit lanes:
    //   r01 = [px0 | px1], r23 = [px2 | px3] -> p0123 = [px0, px2 | px1, px3]
    //   p4567 = [px4, px6 | px5, px7]
    //   packus_epi16(p0123, p4567) = [px0, px2, px4, px6 | px1, px3, px5, px7] (8x uint32)
    //   Wait: permutevar8x32 with [0,4,1,5,2,6,3,7] restores [px0,px1,px2,px3,px4,px5,px6,px7] in 1 instruction!
    const __m256i p0123  = _mm256_packus_epi32(r01, r23);
    const __m256i p4567  = _mm256_packus_epi32(r45, r67);
    const __m256i packed = _mm256_packus_epi16(p0123, p4567);
    const __m256i order  = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
    const __m256i res_all = _mm256_permutevar8x32_epi32(packed, order);

    // Build 32-byte write mask: RGB bytes get active[i], X byte gets 0 (preserved!)
    const __m256i act_dup = _mm256_broadcastsi128_si256(active8);
    const __m256i act_shuf = _mm256_setr_epi8(
        0,0,0,-1, 1,1,1,-1, 2,2,2,-1, 3,3,3,-1,
        4,4,4,-1, 5,5,5,-1, 6,6,6,-1, 7,7,7,-1);
    const __m256i wmask = _mm256_shuffle_epi8(act_dup, act_shuf);
    const __m256i out   = _mm256_blendv_epi8(d_all, res_all, wmask);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp8), out);
}

// Pure AVX2 branchless Multiply for 8 semi-transparent pixels (ZERO idiv, ZERO int64, ZERO remainder loop!):
// Computes T = s*65025 - ((s-255)*sa + 65025)*d in 32-bit AVX2 (fits in int32!),
// then converts 4 channels (= 1 pixel) to __m256d via vcvtdq2pd, FMA with (da, half), mul by nextafter(1/denom),
// truncates via vcvttpd2dq -> res = min(s - q, 255).
// Automatically exact for da == 0, sa == 255, and all 0 < sa, da < 255!
static __forceinline __m128i avx2_mult_semitrans_1px(
    const __m128i s32,
    const __m128i t32,
    const double da_d,
    const double half_d,
    const double inv_denom_d
) {
    const __m256d t_d   = _mm256_cvtepi32_pd(t32);
    const __m256d num_d = _mm256_fmadd_pd(t_d, _mm256_set1_pd(da_d), _mm256_set1_pd(half_d));
    const __m128i q32   = _mm256_cvttpd_epi32(_mm256_mul_pd(num_d, _mm256_set1_pd(inv_denom_d)));
    return _mm_min_epi32(_mm_sub_epi32(s32, q32), _mm_set1_epi32(255));
}

// AVX2 + zero-idiv replacement for 0x1433FDEE0 (Mode 2: Multiply RGB, arbitrary width & alignment)
void avx2_multiply_rgb_fast(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int64_t groups = br->width >> 3;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const __m128i  v_op        = _mm_set1_epi16(static_cast<short>(opacity));

    const __m256i v_255   = _mm256_set1_epi32(255);
    const __m256i v_65025 = _mm256_set1_epi32(65025);
    const __m256i m01 = _mm256_setr_epi8(
        0,-1,-1,-1, 0,-1,-1,-1, 0,-1,-1,-1, 0,-1,-1,-1,
        1,-1,-1,-1, 1,-1,-1,-1, 1,-1,-1,-1, 1,-1,-1,-1);
    const __m256i m23 = _mm256_setr_epi8(
        2,-1,-1,-1, 2,-1,-1,-1, 2,-1,-1,-1, 2,-1,-1,-1,
        3,-1,-1,-1, 3,-1,-1,-1, 3,-1,-1,-1, 3,-1,-1,-1);
    const __m256i m45 = _mm256_setr_epi8(
        4,-1,-1,-1, 4,-1,-1,-1, 4,-1,-1,-1, 4,-1,-1,-1,
        5,-1,-1,-1, 5,-1,-1,-1, 5,-1,-1,-1, 5,-1,-1,-1);
    const __m256i m67 = _mm256_setr_epi8(
        6,-1,-1,-1, 6,-1,-1,-1, 6,-1,-1,-1, 6,-1,-1,-1,
        7,-1,-1,-1, 7,-1,-1,-1, 7,-1,-1,-1, 7,-1,-1,-1);
    const __m256i act_shuf = _mm256_setr_epi8(
        0,0,0,-1, 1,1,1,-1, 2,2,2,-1, 3,3,3,-1,
        4,4,4,-1, 5,5,5,-1, 6,6,6,-1, 7,7,7,-1);
    const __m256i order = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);

    for (int32_t y = 0; y < br->height; ++y) {
        int64_t g = 0;
        while (g < groups) {
            // v3.7.34: 32-pixel fast transparent-alpha skip (4x fewer loads on sparse animation cels!)
            if (g + 4 <= groups) {
                const __m256i a32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a_row + g * 8));
                if (_mm256_testz_si256(a32, a32)) {
                    g += 4;
                    continue;
                }
            }
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) {
                ++g;
                continue;
            }

            const uint8_t* sa_p = src_a_row + g * 8;
            uint8_t*       da_p = dst_a_row + g * 8;
            const uint8_t* sp8  = src_rgb_row + g * 32;
            uint8_t*       dp8  = dst_rgb_row + g * 32;
            ++g;

            uint64_t da8 = 0;
            std::memcpy(&da8, da_p, 8);

            const __m128i raw8  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_p));
            const __m128i raw16 = _mm_cvtepu8_epi16(raw8);
            const __m128i eff16 = (opacity >= 256u) ? raw16 : _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
            const __m128i eff8  = _mm_packus_epi16(eff16, eff16);
            const __m128i nz_sa = _mm_andnot_si128(_mm_cmpeq_epi8(raw8, _mm_setzero_si128()), _mm_set1_epi8(-1));

            // FAST PATH 1: Destination is fully opaque OR preserve-alpha (comp_a == 0)
            if (da8 == 0xFFFFFFFFFFFFFFFFULL || comp_a == 0) {
                if (comp_a == 0 && da8 == 0) continue;
                __m128i active = nz_sa;
                if (comp_a == 0) {
                    const __m128i da_v  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(da_p));
                    const __m128i nz_da = _mm_andnot_si128(_mm_cmpeq_epi8(da_v, _mm_setzero_si128()), _mm_set1_epi8(-1));
                    active = _mm_and_si128(nz_sa, nz_da);
                }
                avx2_multiply_8px_effda255(sp8, dp8, eff8, active);
                continue;
            }

            // FAST PATH 1b (v3.7.33): Completely transparent destination (da8 == 0, comp_a != 0)!
            // Common on animation cels & folder compositing; bit-exact with ref_multiply_rgb_fast:
            //   dp[0..2] = sp[0..2] where raw_sa != 0 (byte 3 preserved), da_p[0..7] = eff8!
            if (da8 == 0ULL) {
                const __m256i s_all = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp8));
                const __m256i d_all = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp8));
                const __m256i wmask = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(nz_sa), act_shuf);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp8), _mm256_blendv_epi8(d_all, s_all, wmask));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(da_p), eff8);
                continue;
            }

            // FAST PATH 2: Semi-transparent destination (comp_a != 0, some da < 255)
            // Update 8 dst_alpha bytes & gather out_a/da for the 8 pixels
            alignas(16) uint8_t eff_arr[16];
            _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_arr), eff8);
            uint8_t da_orig[8];
            uint8_t oa_arr[8];
            for (int i = 0; i < 8; ++i) {
                const uint32_t da = da_p[i];
                da_orig[i] = static_cast<uint8_t>(da);
                if (sa_p[i] == 0) {
                    oa_arr[i] = 0;
                } else {
                    const uint8_t oa = g_luts.mult_out_a[eff_arr[i]][da];
                    oa_arr[i] = oa;
                    da_p[i]   = oa;
                }
            }

            const __m256i s_all   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp8));
            const __m256i d_all   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp8));
            const __m256i sa_dup  = _mm256_broadcastsi128_si256(eff8);

            const __m128i s_lo128 = _mm256_castsi256_si128(s_all);
            const __m128i s_hi128 = _mm256_extracti128_si256(s_all, 1);
            const __m128i d_lo128 = _mm256_castsi256_si128(d_all);
            const __m128i d_hi128 = _mm256_extracti128_si256(d_all, 1);

            auto compute_2px = [&](const __m128i sb, const __m128i db, const __m256i sa_v, int idx0) -> __m256i {
                const __m256i s32 = _mm256_cvtepu8_epi32(sb);
                const __m256i d32 = _mm256_cvtepu8_epi32(db);
                // T = s*65025 - ((s - 255)*sa + 65025)*d
                const __m256i b32 = _mm256_mullo_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(s32, v_255), sa_v), v_65025), d32);
                const __m256i t32 = _mm256_sub_epi32(_mm256_mullo_epi32(s32, v_65025), b32);

                const uint32_t oa0 = oa_arr[idx0];
                const uint32_t oa1 = oa_arr[idx0 + 1];
                const __m128i r0 = avx2_mult_semitrans_1px(
                    _mm256_castsi256_si128(s32), _mm256_castsi256_si128(t32),
                    static_cast<double>(da_orig[idx0]), g_luts.mult_half_d[oa0], g_luts.mult_inv_denom[oa0]);
                const __m128i r1 = avx2_mult_semitrans_1px(
                    _mm256_extracti128_si256(s32, 1), _mm256_extracti128_si256(t32, 1),
                    static_cast<double>(da_orig[idx0 + 1]), g_luts.mult_half_d[oa1], g_luts.mult_inv_denom[oa1]);
                return _mm256_set_m128i(r1, r0);
            };

            const __m256i r01 = compute_2px(s_lo128, d_lo128, _mm256_shuffle_epi8(sa_dup, m01), 0);
            const __m256i r23 = compute_2px(_mm_srli_si128(s_lo128, 8), _mm_srli_si128(d_lo128, 8), _mm256_shuffle_epi8(sa_dup, m23), 2);
            const __m256i r45 = compute_2px(s_hi128, d_hi128, _mm256_shuffle_epi8(sa_dup, m45), 4);
            const __m256i r67 = compute_2px(_mm_srli_si128(s_hi128, 8), _mm_srli_si128(d_hi128, 8), _mm256_shuffle_epi8(sa_dup, m67), 6);

            const __m256i packed  = _mm256_packus_epi16(_mm256_packus_epi32(r01, r23), _mm256_packus_epi32(r45, r67));
            const __m256i res_all = _mm256_permutevar8x32_epi32(packed, order);
            const __m256i wmask   = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(nz_sa), act_shuf);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp8), _mm256_blendv_epi8(d_all, res_all, wmask));
        }

        // v3.7.34: Exact zero-idiv < 8 px tail (eliminates 4,686+ unaligned/odd-width scalar fallbacks!)
        for (int64_t x = groups * 8; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0u) continue;
            const uint32_t sa = (opacity >= 256u) ? raw_sa : ((raw_sa * opacity) >> 8);
            const uint32_t da = dst_a_row[x];
            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            if (da == 0u) {
                if (comp_a) {
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                }
                continue;
            }
            if (da == 255u || comp_a == 0) {
                for (int c = 0; c < 3; ++c) {
                    const int32_t s = sp[c];
                    const int32_t d = dp[c];
                    const uint32_t num = static_cast<uint32_t>(d * (255 - s) * static_cast<int32_t>(sa) + 32512);
                    const uint32_t q   = static_cast<uint32_t>((static_cast<uint64_t>(num) * 0x81018203ULL) >> 47);
                    int32_t r = d - static_cast<int32_t>(q);
                    if (r > s) --r;
                    dp[c] = static_cast<uint8_t>(r);
                }
                continue;
            }
            const uint8_t oa = g_luts.mult_out_a[sa][da];
            dst_a_row[x] = oa;
            const __m128i s32 = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(*reinterpret_cast<const int32_t*>(sp)));
            const __m128i d32 = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(*reinterpret_cast<const int32_t*>(dp)));
            const __m128i sa_v = _mm_set1_epi32(static_cast<int32_t>(sa));
            const __m128i b32 = _mm_mullo_epi32(
                _mm_add_epi32(_mm_mullo_epi32(_mm_sub_epi32(s32, _mm_set1_epi32(255)), sa_v), _mm_set1_epi32(65025)),
                d32);
            const __m128i t32 = _mm_sub_epi32(_mm_mullo_epi32(s32, _mm_set1_epi32(65025)), b32);
            const __m128i r32 = avx2_mult_semitrans_1px(
                s32, t32, static_cast<double>(da), g_luts.mult_half_d[oa], g_luts.mult_inv_denom[oa]);
            const uint32_t pk = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packus_epi32(r32, r32), _mm_setzero_si128())));
            dp[0] = static_cast<uint8_t>(pk);
            dp[1] = static_cast<uint8_t>(pk >> 8);
            dp[2] = static_cast<uint8_t>(pk >> 16);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// ============================================================================
// UNIFIED 16-BIT AVX2 + LUT TEMPLATE BLEND ENGINE
// Covers 10 major CSP blend modes bit-exact with CLIPStudioPaint.exe:
//   1=Darken, 4=Linear Burn, 5=Subtract, 7=Lighten, 8=Screen,
//   11=Add, 12=Add (Glow), 14=Overlay, 16=Hard Light, 21=Difference
// Supports: arbitrary width, opacity 0..256, masked & unmasked, comp_a=0/1!
// ============================================================================
template <int Mode>
static __forceinline __m256i avx2_blend_op_u16(const __m256i s, const __m256i d) {
    const __m256i v_255    = _mm256_set1_epi16(255);
    const __m256i v_127    = _mm256_set1_epi16(127);
    const __m256i v_128    = _mm256_set1_epi16(128);
    const __m256i v_zero   = _mm256_setzero_si256();
    const __m256i v_inv255 = _mm256_set1_epi16(static_cast<short>(0x8081));

    if constexpr (Mode == 1) { // Darken
        return _mm256_min_epi16(s, d);
    } else if constexpr (Mode == 4) { // Linear Burn: max(0, s + d - 255)
        return _mm256_max_epi16(_mm256_sub_epi16(_mm256_add_epi16(s, d), v_255), v_zero);
    } else if constexpr (Mode == 5) { // Subtract: max(0, d - s)
        return _mm256_subs_epu16(d, s);
    } else if constexpr (Mode == 7) { // Lighten
        return _mm256_max_epi16(s, d);
    } else if constexpr (Mode == 8) { // Screen: s + d - (s*d + 127)/255
        const __m256i sd = _mm256_add_epi16(_mm256_mullo_epi16(s, d), v_127);
        const __m256i q  = _mm256_srli_epi16(_mm256_mulhi_epu16(sd, v_inv255), 7);
        return _mm256_sub_epi16(_mm256_add_epi16(s, d), q);
    } else if constexpr (Mode == 11) { // Add: min(255, s + d)
        return _mm256_min_epi16(_mm256_add_epi16(s, d), v_255);
    } else if constexpr (Mode == 12) { // Add (Glow): s + d (clamped after step 1!)
        return _mm256_add_epi16(s, d);
    } else if constexpr (Mode == 14 || Mode == 16) { // Overlay (ctrl=d) / Hard Light (ctrl=s)
        const __m256i sd     = _mm256_mullo_epi16(s, d);
        // Low branch (ctrl < 128): (2*s*d + 127) / 255  (fits in uint16 <= 64897 whenever ctrl < 128!)
        const __m256i lo_num = _mm256_add_epi16(_mm256_slli_epi16(sd, 1), v_127);
        const __m256i lo     = _mm256_srli_epi16(_mm256_mulhi_epu16(lo_num, v_inv255), 7);
        // High branch (ctrl >= 128): 2*(s + d - (s*d + 127)/255) - 255
        const __m256i q      = _mm256_srli_epi16(_mm256_mulhi_epu16(_mm256_add_epi16(sd, v_127), v_inv255), 7);
        const __m256i scr    = _mm256_sub_epi16(_mm256_add_epi16(s, d), q);
        const __m256i hi     = _mm256_sub_epi16(_mm256_slli_epi16(scr, 1), v_255);
        const __m256i ctrl   = (Mode == 14) ? d : s;
        const __m256i is_lo  = _mm256_cmpgt_epi16(v_128, ctrl);
        return _mm256_blendv_epi8(hi, lo, is_lo);
    } else if constexpr (Mode == 21) { // Difference: |d - s|
        return _mm256_abs_epi16(_mm256_sub_epi16(d, s));
    } else {
        return s;
    }
}

template <int Mode>
static __forceinline uint32_t scalar_blend_op(uint32_t s, uint32_t d) {
    if constexpr (Mode == 1)  return (s < d) ? s : d;
    else if constexpr (Mode == 4)  return (s + d > 255u) ? (s + d - 255u) : 0u;
    else if constexpr (Mode == 5)  return (d > s) ? (d - s) : 0u;
    else if constexpr (Mode == 7)  return (s > d) ? s : d;
    else if constexpr (Mode == 8)  return s + d - ((s * d + 127u) / 255u);
    else if constexpr (Mode == 11) return (s + d < 255u) ? (s + d) : 255u;
    else if constexpr (Mode == 12) return s + d;
    else if constexpr (Mode == 14) return (d < 128u) ? ((2u * s * d + 127u) / 255u) : (2u * (s + d - ((s * d + 127u) / 255u)) - 255u);
    else if constexpr (Mode == 16) return (s < 128u) ? ((2u * s * d + 127u) / 255u) : (2u * (s + d - ((s * d + 127u) / 255u)) - 255u);
    else if constexpr (Mode == 21) return (d > s) ? (d - s) : (s - d);
    else return s;
}

template <int Mode>
static void avx2_template_blend_impl(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;

    constexpr bool kAdditiveAlpha = (Mode == 8 || Mode == 16);
    constexpr bool kClampAfter    = (Mode == 12);

    const int64_t  groups      = br->width >> 3;
    const int32_t  tail_start  = static_cast<int32_t>(groups << 3);
    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const __m128i  v_op        = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i  v_inv255_s  = _mm_set1_epi16(static_cast<short>(0x8081));
    const __m256i  v_255_16    = _mm256_set1_epi16(255);

    const __m256i shuf_lo = _mm256_setr_epi8(
        0, 1, 0, 1, 0, 1, -1, -1,  2, 3, 2, 3, 2, 3, -1, -1,
        4, 5, 4, 5, 4, 5, -1, -1,  6, 7, 6, 7, 6, 7, -1, -1);
    const __m256i shuf_hi = _mm256_setr_epi8(
         8,  9,  8,  9,  8,  9, -1, -1, 10, 11, 10, 11, 10, 11, -1, -1,
        12, 13, 12, 13, 12, 13, -1, -1, 14, 15, 14, 15, 14, 15, -1, -1);
    const __m256i act_shuf = _mm256_setr_epi8(
        0,0,0,-1, 1,1,1,-1, 2,2,2,-1, 3,3,3,-1,
        4,4,4,-1, 5,5,5,-1, 6,6,6,-1, 7,7,7,-1);

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;

            uint64_t mk8 = 0xFFFFFFFFFFFFFFFFULL;
            if (mask_row) {
                std::memcpy(&mk8, mask_row + g * 8, 8);
                if (mk8 == 0) continue;
            }

            const uint8_t* sa_p = src_a_row + g * 8;
            uint8_t*       da_p = dst_a_row + g * 8;
            const uint8_t* sp8  = src_rgb_row + g * 32;
            uint8_t*       dp8  = dst_rgb_row + g * 32;

            uint64_t da8 = 0;
            std::memcpy(&da8, da_p, 8);
            if (comp_a == 0 && da8 == 0) continue;

            // Compute effective 8-pixel alpha and active mask in SSE2
            const __m128i raw8  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_p));
            __m128i active      = _mm_andnot_si128(_mm_cmpeq_epi8(raw8, _mm_setzero_si128()), _mm_set1_epi8(-1));
            __m128i eff16       = _mm_cvtepu8_epi16(raw8);
            if (opacity < 256u) {
                eff16 = _mm_srli_epi16(_mm_mullo_epi16(eff16, v_op), 8);
            }
            if (mask_row) {
                const __m128i mk_v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(mask_row + g * 8));
                const __m128i nz_m = _mm_andnot_si128(_mm_cmpeq_epi8(mk_v, _mm_setzero_si128()), _mm_set1_epi8(-1));
                active             = _mm_and_si128(active, nz_m);
                const __m128i mk16 = _mm_cvtepu8_epi16(mk_v);
                eff16              = _mm_srli_epi16(_mm_mulhi_epu16(_mm_mullo_epi16(eff16, mk16), v_inv255_s), 7);
            }
            const __m128i eff8 = _mm_packus_epi16(eff16, eff16);

            const __m256i s_bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sp8));
            const __m256i d_bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp8));
            const __m256i s_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(s_bytes));
            const __m256i d_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(d_bytes));
            const __m256i s_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(s_bytes, 1));
            const __m256i d_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(d_bytes, 1));

            const __m256i b_lo = avx2_blend_op_u16<Mode>(s_lo, d_lo);
            const __m256i b_hi = avx2_blend_op_u16<Mode>(s_hi, d_hi);

            // FAST PATH 1: Opaque destination (da8 == 0xFF..FF) OR preserve alpha (comp_a == 0)
            // -> ZERO LUT! Pure 16-bit AVX2!
            if (da8 == 0xFFFFFFFFFFFFFFFFULL || comp_a == 0) {
                if (comp_a == 0) {
                    const __m128i da_v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(da_p));
                    const __m128i nz_d = _mm_andnot_si128(_mm_cmpeq_epi8(da_v, _mm_setzero_si128()), _mm_set1_epi8(-1));
                    active             = _mm_and_si128(active, nz_d);
                }
                const __m128i t8_v = sse_t_q15_from_8u8(eff8);
                const __m256i t_dup = _mm256_broadcastsi128_si256(t8_v);
                const __m256i t_lo  = _mm256_shuffle_epi8(t_dup, shuf_lo);
                const __m256i t_hi  = _mm256_shuffle_epi8(t_dup, shuf_hi);

                __m256i out_lo = _mm256_add_epi16(d_lo, _mm256_mulhrs_epi16(_mm256_sub_epi16(b_lo, d_lo), t_lo));
                __m256i out_hi = _mm256_add_epi16(d_hi, _mm256_mulhrs_epi16(_mm256_sub_epi16(b_hi, d_hi), t_hi));
                if constexpr (kClampAfter) {
                    out_lo = _mm256_min_epi16(out_lo, v_255_16);
                    out_hi = _mm256_min_epi16(out_hi, v_255_16);
                }
                const __m256i packed = _mm256_packus_epi16(out_lo, out_hi);
                const __m256i fixed  = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
                const __m256i wmask  = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(active), act_shuf);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp8), _mm256_blendv_epi8(d_bytes, fixed, wmask));
                continue;
            }

            // FAST PATH 2: Semi-transparent destination (comp_a != 0, some da < 255)
            // 2-step Q15 lerp via L2 LUTs (ZERO div, ZERO per-pixel branch!)
            alignas(16) uint8_t  eff_arr[16];
            alignas(16) uint8_t  act_arr[16];
            alignas(16) uint16_t w1_arr[8];
            alignas(16) uint16_t w2_arr[8];
            _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_arr), eff8);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(act_arr), active);

            for (int i = 0; i < 8; ++i) {
                if (act_arr[i] == 0) {
                    w1_arr[i] = 0;
                    w2_arr[i] = 0;
                    continue;
                }
                const uint32_t sa = eff_arr[i];
                const uint32_t da = da_p[i];
                if (da == 0) {
                    da_p[i]   = static_cast<uint8_t>(sa);
                    w1_arr[i] = 0;
                    w2_arr[i] = 0; // step 2: s + mulhrs(m - s, 0) = s!
                } else if (da == 255u) {
                    w1_arr[i] = g_luts.t_q15[sa];
                    w2_arr[i] = 32767u; // step 2: s + mulhrs(m - s, 32767) = m!
                } else {
                    w1_arr[i] = g_luts.tpl_w_sa[sa][da];
                    w2_arr[i] = g_luts.tpl_w_da[sa][da];
                    if constexpr (kAdditiveAlpha) {
                        const uint32_t sum_a = sa + da;
                        da_p[i] = static_cast<uint8_t>(sum_a < 255u ? sum_a : 255u);
                    } else {
                        da_p[i] = g_luts.mult_out_a[sa][da];
                    }
                }
            }

            const __m256i w1_dup = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(w1_arr)));
            const __m256i w2_dup = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(w2_arr)));

            __m256i m_lo = _mm256_add_epi16(d_lo, _mm256_mulhrs_epi16(_mm256_sub_epi16(b_lo, d_lo), _mm256_shuffle_epi8(w1_dup, shuf_lo)));
            __m256i m_hi = _mm256_add_epi16(d_hi, _mm256_mulhrs_epi16(_mm256_sub_epi16(b_hi, d_hi), _mm256_shuffle_epi8(w1_dup, shuf_hi)));
            if constexpr (kClampAfter) {
                m_lo = _mm256_min_epi16(m_lo, v_255_16);
                m_hi = _mm256_min_epi16(m_hi, v_255_16);
            }

            const __m256i out_lo = _mm256_add_epi16(s_lo, _mm256_mulhrs_epi16(_mm256_sub_epi16(m_lo, s_lo), _mm256_shuffle_epi8(w2_dup, shuf_lo)));
            const __m256i out_hi = _mm256_add_epi16(s_hi, _mm256_mulhrs_epi16(_mm256_sub_epi16(m_hi, s_hi), _mm256_shuffle_epi8(w2_dup, shuf_hi)));

            const __m256i packed = _mm256_packus_epi16(out_lo, out_hi);
            const __m256i fixed  = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
            const __m256i wmask  = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(active), act_shuf);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp8), _mm256_blendv_epi8(d_bytes, fixed, wmask));
        }

        // Scalar tail for non-multiple-of-8 widths (0..7 pixels)
        for (int32_t x = tail_start; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) continue;
            uint32_t mk = 255u;
            if (mask_row) {
                mk = mask_row[x];
                if (mk == 0) continue;
            }
            uint32_t sa = (raw_sa * opacity) >> 8;
            if (mask_row) sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);

            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            const uint32_t da = dst_a_row[x];
            if (da == 0) {
                if (comp_a) {
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                }
                continue;
            }
            const uint32_t b0 = scalar_blend_op<Mode>(sp[0], dp[0]);
            const uint32_t b1 = scalar_blend_op<Mode>(sp[1], dp[1]);
            const uint32_t b2 = scalar_blend_op<Mode>(sp[2], dp[2]);
            if (da >= 255u || comp_a == 0) {
                const uint32_t t = (sa >= 255u) ? 32768u : ((sa * 257u + 1u) >> 1);
                const uint32_t inv_t = 32768u - t;
                uint32_t o0 = (b0 * t + dp[0] * inv_t + 16384u) >> 15;
                uint32_t o1 = (b1 * t + dp[1] * inv_t + 16384u) >> 15;
                uint32_t o2 = (b2 * t + dp[2] * inv_t + 16384u) >> 15;
                if constexpr (kClampAfter) {
                    if (o0 > 255u) o0 = 255u;
                    if (o1 > 255u) o1 = 255u;
                    if (o2 > 255u) o2 = 255u;
                }
                dp[0] = static_cast<uint8_t>(o0);
                dp[1] = static_cast<uint8_t>(o1);
                dp[2] = static_cast<uint8_t>(o2);
            } else {
                const uint32_t w1  = g_luts.tpl_w_sa[sa][da];
                const uint32_t iw1 = 32768u - w1;
                uint32_t m0 = (b0 * w1 + dp[0] * iw1 + 16384u) >> 15;
                uint32_t m1 = (b1 * w1 + dp[1] * iw1 + 16384u) >> 15;
                uint32_t m2 = (b2 * w1 + dp[2] * iw1 + 16384u) >> 15;
                if constexpr (kClampAfter) {
                    if (m0 > 255u) m0 = 255u;
                    if (m1 > 255u) m1 = 255u;
                    if (m2 > 255u) m2 = 255u;
                }
                const uint32_t w2  = g_luts.tpl_w_da[sa][da];
                const uint32_t iw2 = 32768u - w2;
                dp[0] = static_cast<uint8_t>((m0 * w2 + sp[0] * iw2 + 16384u) >> 15);
                dp[1] = static_cast<uint8_t>((m1 * w2 + sp[1] * iw2 + 16384u) >> 15);
                dp[2] = static_cast<uint8_t>((m2 * w2 + sp[2] * iw2 + 16384u) >> 15);
                if constexpr (kAdditiveAlpha) {
                    const uint32_t sum_a = sa + da;
                    dst_a_row[x] = static_cast<uint8_t>(sum_a < 255u ? sum_a : 255u);
                } else {
                    dst_a_row[x] = g_luts.mult_out_a[sa][da];
                }
            }
        }

        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

bool avx2_template_blend_rgb(PWBlockRender* br, int32_t blend_mode) {
    switch (blend_mode) {
        case 1:  avx2_template_blend_impl<1>(br);  return true;
        case 4:  avx2_template_blend_impl<4>(br);  return true;
        case 5:  avx2_template_blend_impl<5>(br);  return true;
        case 7:  avx2_template_blend_impl<7>(br);  return true;
        case 8:  avx2_template_blend_impl<8>(br);  return true;
        case 11: avx2_template_blend_impl<11>(br); return true;
        case 12: avx2_template_blend_impl<12>(br); return true;
        case 14: avx2_template_blend_impl<14>(br); return true;
        case 16: avx2_template_blend_impl<16>(br); return true;
        case 21: avx2_template_blend_impl<21>(br); return true;
        default: return false;
    }
}

} // namespace csp_turbo
