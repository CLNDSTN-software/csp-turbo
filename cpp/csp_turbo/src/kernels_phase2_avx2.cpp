#include "pw_block_render.hpp"
#include "turbo_luts.hpp"

#include <cstring>
#include <immintrin.h>

// CRITICAL: Disable FMA contraction so AVX2 vmulpd+vaddpd matches CSP's SSE2 mulsd+addsd bit-for-bit!
#pragma fp_contract(off)

namespace csp_turbo {

// Shared inline AVX2 8-pixel Q15 lerp preserving byte 3 (X channel) of destination
static __forceinline void p2_lerp_8px_preserve_x(
    const __m256i s_bytes,
    uint8_t* __restrict dp,
    const __m128i t8_vec
) {
    const __m256i d_bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));
    const __m256i s_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(s_bytes));
    const __m256i d_lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(d_bytes));
    const __m256i s_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(s_bytes, 1));
    const __m256i d_hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(d_bytes, 1));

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

static __forceinline __m128i p2_t_q15_from_8u8(const __m128i sa8_u8) {
    const __m128i sa16 = _mm_cvtepu8_epi16(sa8_u8);
    const __m128i prod = _mm_add_epi16(_mm_slli_epi16(sa16, 8), sa16);
    return _mm_srli_epi16(_mm_adds_epu16(prod, _mm_set1_epi16(1)), 1);
}

static __forceinline void p2_build_tint_lut(const PWBlockRender* br, uint32_t tint_lut[256]) {
    const uint32_t dr = static_cast<uint32_t>(br->sub_color[0]);
    const uint32_t dg = static_cast<uint32_t>(br->sub_color[1]);
    const uint32_t db = static_cast<uint32_t>(br->sub_color[2]);
    const uint32_t lr = static_cast<uint32_t>(br->main_color[0]);
    const uint32_t lg = static_cast<uint32_t>(br->main_color[1]);
    const uint32_t lb = static_cast<uint32_t>(br->main_color[2]);

    tint_lut[0]   = (db & 0xFFu) | ((dg & 0xFFu) << 8) | ((dr & 0xFFu) << 16);
    tint_lut[255] = (lb & 0xFFu) | ((lg & 0xFFu) << 8) | ((lr & 0xFFu) << 16);
    for (uint32_t lum = 1; lum < 255; ++lum) {
        const uint32_t t   = ((lum * 0x101u) + 1u) >> 1;
        const uint32_t inv = 0x8000u - t;
        const uint32_t r = (t * lr + inv * dr + 0x4000u) >> 15;
        const uint32_t g = (t * lg + inv * dg + 0x4000u) >> 15;
        const uint32_t b = (t * lb + inv * db + 0x4000u) >> 15;
        tint_lut[lum] = (b & 0xFFu) | ((g & 0xFFu) << 8) | ((r & 0xFFu) << 16);
    }
}

// Bit-exact AVX2 8-pixel RGB -> luminance (0..255) matching 0x1421267E0 + `* 255.0` -> cvttsd2si.
// Exact addition order: ((G * 0.586611) + (R * 0.298912)) + (B * 0.114478), / 255.0, clamp [0,1], * 255.0.
static __forceinline __m256i p2_avx2_rgb_lum_8px(const __m256i bgra8) {
    const __m256i mask_ff = _mm256_set1_epi32(0xFF);
    const __m256i b32 = _mm256_and_si256(bgra8, mask_ff);
    const __m256i g32 = _mm256_and_si256(_mm256_srli_epi32(bgra8, 8), mask_ff);
    const __m256i r32 = _mm256_and_si256(_mm256_srli_epi32(bgra8, 16), mask_ff);

    const __m256d wg    = _mm256_set1_pd(0.586611);
    const __m256d wr    = _mm256_set1_pd(0.298912);
    const __m256d wb    = _mm256_set1_pd(0.114478);
    const __m256d v255  = _mm256_set1_pd(255.0);
    const __m256d v1    = _mm256_set1_pd(1.0);
    const __m256d v0    = _mm256_setzero_pd();

    auto eval4 = [&](__m128i r4, __m128i g4, __m128i b4) -> __m128i {
        __m256d dg = _mm256_mul_pd(_mm256_cvtepi32_pd(g4), wg);
        __m256d dr = _mm256_mul_pd(_mm256_cvtepi32_pd(r4), wr);
        __m256d db = _mm256_mul_pd(_mm256_cvtepi32_pd(b4), wb);
        __m256d s  = _mm256_add_pd(_mm256_add_pd(dg, dr), db);
        s = _mm256_div_pd(s, v255);
        s = _mm256_min_pd(v1, _mm256_max_pd(v0, s));
        s = _mm256_mul_pd(s, v255);
        return _mm256_cvttpd_epi32(s);
    };

    const __m128i lo = eval4(_mm256_castsi256_si128(r32), _mm256_castsi256_si128(g32), _mm256_castsi256_si128(b32));
    const __m128i hi = eval4(_mm256_extracti128_si256(r32, 1), _mm256_extracti128_si256(g32, 1), _mm256_extracti128_si256(b32, 1));
    return _mm256_set_m128i(hi, lo);
}

static __forceinline uint32_t p2_scalar_rgb_lum(uint32_t r, uint32_t g, uint32_t b) {
    double s = ((static_cast<double>(g) * 0.586611 + static_cast<double>(r) * 0.298912)
                + static_cast<double>(b) * 0.114478) / 255.0;
    if (s > 1.0) s = 1.0;
    else if (s < 0.0) s = 0.0;
    return static_cast<uint32_t>(static_cast<int64_t>(s * 255.0));
}

// Shared scalar LUT-based Normal composite for 1 pixel (handles comp_a = 0/1, zero divisions)
static __forceinline void p2_scalar_normal_px(
    uint8_t* dp,
    uint8_t* da_p,
    uint32_t bgra,
    uint32_t sa,
    int32_t comp_a
) {
    if (sa == 0) return;
    const uint8_t sb = static_cast<uint8_t>(bgra & 0xFFu);
    const uint8_t sg = static_cast<uint8_t>((bgra >> 8) & 0xFFu);
    const uint8_t sr = static_cast<uint8_t>((bgra >> 16) & 0xFFu);
    if (sa >= 255u) {
        if (comp_a) *da_p = 255;
        dp[0] = sb; dp[1] = sg; dp[2] = sr;
        return;
    }
    const uint32_t da = *da_p;
    if (da == 0) {
        if (comp_a) {
            *da_p = static_cast<uint8_t>(sa);
            dp[0] = sb; dp[1] = sg; dp[2] = sr;
        }
        return;
    }
    uint32_t t;
    if (comp_a) {
        *da_p = g_luts.normal_out_a[sa][da];
        t     = g_luts.normal_blend_t[sa][da];
    } else {
        t = g_luts.t_q15[sa];
    }
    const uint32_t inv = 32768u - t;
    dp[0] = static_cast<uint8_t>((sb * t + dp[0] * inv + 16384u) >> 15);
    dp[1] = static_cast<uint8_t>((sg * t + dp[1] * inv + 16384u) >> 15);
    dp[2] = static_cast<uint8_t>((sr * t + dp[2] * inv + 16384u) >> 15);
}

// Blend 8 pre-tinted/source BGRA pixels with 8 effective alphas onto dst (handles comp_a = 0/1)
static __forceinline void p2_avx2_normal_blend_8px(
    const __m256i s_bgra,
    uint8_t* __restrict dp,
    uint8_t* __restrict da_p,
    const uint8_t eff_a[8],
    int32_t comp_a
) {
    uint64_t ea8 = 0;
    std::memcpy(&ea8, eff_a, 8);
    if (ea8 == 0) return;

    uint64_t da8 = 0;
    std::memcpy(&da8, da_p, 8);

    if (da8 == 0xFFFFFFFFFFFFFFFFULL) {
        const __m128i ea_v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(eff_a));
        p2_lerp_8px_preserve_x(s_bgra, dp, p2_t_q15_from_8u8(ea_v));
        return;
    }
    if (comp_a && ea8 == 0xFFFFFFFFFFFFFFFFULL) {
        // Preserve dst X byte (byte 3 of each pixel)!
        const __m256i d_old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));
        const __m256i xmask = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
        const __m256i res   = _mm256_or_si256(_mm256_andnot_si256(xmask, s_bgra), _mm256_and_si256(xmask, d_old));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp), res);
        std::memcpy(da_p, &ea8, 8);
        return;
    }

    alignas(16) uint16_t t8[8];
    if (comp_a) {
        for (int i = 0; i < 8; ++i) {
            const uint32_t sa = eff_a[i];
            const uint32_t da = da_p[i];
            if (sa == 0) { t8[i] = 0; continue; }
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
            const uint32_t sa = eff_a[i];
            if (sa == 0) { t8[i] = 0; continue; }
            if (sa >= 255u) t8[i] = 32767;
            else if (da_p[i] == 0) t8[i] = 0;
            else t8[i] = g_luts.t_q15[sa];
        }
    }
    p2_lerp_8px_preserve_x(s_bgra, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(t8)));
}

// Apply tone_mode (0/1/2) + alpha_threshold_en + optional mask on 1 pixel
static __forceinline void p2_eval_tone_and_mask_1px(
    const PWBlockRender* br,
    uint32_t& a,
    uint32_t& lum,
    const uint8_t* mask_ptr,
    int32_t x
) {
    if (mask_ptr) {
        const uint32_t mk = mask_ptr[x];
        if (mk == 0) { a = 0; return; }
        if (br->mask_threshold_en && static_cast<uint32_t>(br->mask_threshold) > mk) {
            a = 0; lum = 255u;
            if (br->alpha_threshold_en) a = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
            return;
        }
    }

    const int32_t mode = br->tone_mode;
    if (mode == 2) {
        if (br->tone_flag_88) {
            uint32_t tmp = (static_cast<uint32_t>(br->opacity) * a) >> 8;
            a = (static_cast<uint32_t>(br->alpha_threshold) <= tmp) ? 255u : 0u;
        } else {
            uint32_t tmp = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
            a = (tmp * static_cast<uint32_t>(br->opacity)) >> 8;
        }
        if (a == 0) {
            lum = 255u;
        } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
            if (br->src_format_flags & 0x20u) a = 255u;
            lum = (br->draw_black != 0) ? 0u : 255u;
        } else {
            const uint32_t orig_lum = lum;
            lum = (static_cast<uint32_t>(br->color_threshold) <= orig_lum) ? 255u : 0u;
            if (br->draw_black == 0) {
                if (static_cast<uint32_t>(br->color_threshold) > orig_lum) { a = 0u; lum = 255u; }
            } else if (br->draw_white == 0) {
                if (static_cast<uint32_t>(br->color_threshold) <= orig_lum) { a = 0u; lum = 255u; }
            }
        }
    } else {
        a = (static_cast<uint32_t>(br->opacity) * a) >> 8;
        if (mode == 1 || (br->src_format_flags & 0x20u) == 0u) {
            if (a == 0) {
                lum = 255u;
            } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
                if (br->draw_black == 0) lum = 255u;
                else if (br->draw_white == 0) lum = 0u;
            } else if (br->draw_black == 0) {
                a = static_cast<uint32_t>((static_cast<uint64_t>(a * lum) * 0x80808081ULL) >> 39);
                lum = 255u;
            } else if (br->draw_white == 0) {
                a = static_cast<uint32_t>((static_cast<uint64_t>(a * (255u - lum)) * 0x80808081ULL) >> 39);
                lum = 0u;
            }
        }
    }
    if (br->alpha_threshold_en) {
        a = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
    }
    if (mask_ptr && !br->mask_threshold_en) {
        const uint32_t mk = mask_ptr[x];
        a = static_cast<uint32_t>((static_cast<uint64_t>(a * mk) * 0x80808081ULL) >> 39);
        if (br->alpha_threshold_en) {
            a = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
        }
    }
}

// ============================================================================
// 1. AVX2 Normal RGB Layer Color (Light Table / Onion Skin — 0x143402E00 / 0x143403380)
// ============================================================================
void avx2_normal_rgb_layer_color(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;

    alignas(64) uint32_t tint_lut[256];
    p2_build_tint_lut(br, tint_lut);

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    const int64_t  groups      = br->width >> 3;
    const int32_t  tail_x      = static_cast<int32_t>(groups << 3);
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const bool     simple_mode = (br->tone_mode == 0 && br->alpha_threshold_en == 0 && br->mask_threshold_en == 0);

    const __m128i v_op     = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i v_inv255 = _mm_set1_epi16(static_cast<short>(0x8081));

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            if (mask_row) {
                uint64_t mk8 = 0;
                std::memcpy(&mk8, mask_row + g * 8, 8);
                if (mk8 == 0) continue;
            }

            const __m256i bgra8 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
            const __m256i lum8  = p2_avx2_rgb_lum_8px(bgra8);

            if (simple_mode) {
                // Fast vectorized Light Table / Onion Skin path: gather tinted RGB + SIMD effective alpha!
                const __m256i tinted = _mm256_i32gather_epi32(reinterpret_cast<const int*>(tint_lut), lum8, 4);
                const __m128i raw16  = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a_row + g * 8)));
                __m128i eff16        = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                if (mask_row) {
                    const __m128i mk16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(mask_row + g * 8)));
                    eff16 = _mm_srli_epi16(_mm_mulhi_epu16(_mm_mullo_epi16(eff16, mk16), v_inv255), 7);
                }
                const __m128i eff8_v = _mm_packus_epi16(eff16, eff16);
                alignas(8) uint8_t eff_a[8];
                _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), eff8_v);
                p2_avx2_normal_blend_8px(tinted, dst_rgb_row + g * 32, dst_a_row + g * 8, eff_a, comp_a);
            } else {
                alignas(32) uint32_t lum_arr[8];
                _mm256_store_si256(reinterpret_cast<__m256i*>(lum_arr), lum8);
                alignas(32) uint32_t tinted_arr[8];
                alignas(8)  uint8_t  eff_a[8];
                const int32_t base_x = static_cast<int32_t>(g << 3);
                for (int i = 0; i < 8; ++i) {
                    uint32_t a   = src_a_row[base_x + i];
                    uint32_t lum = lum_arr[i];
                    if (a != 0) p2_eval_tone_and_mask_1px(br, a, lum, mask_row, base_x + i);
                    eff_a[i]      = static_cast<uint8_t>(a);
                    tinted_arr[i] = tint_lut[lum & 0xFFu];
                }
                const __m256i tinted = _mm256_load_si256(reinterpret_cast<const __m256i*>(tinted_arr));
                p2_avx2_normal_blend_8px(tinted, dst_rgb_row + g * 32, dst_a_row + g * 8, eff_a, comp_a);
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            uint32_t a = src_a_row[x];
            if (a == 0) continue;
            const uint8_t* sp = src_rgb_row + x * 4;
            uint32_t lum = p2_scalar_rgb_lum(sp[2], sp[1], sp[0]);
            p2_eval_tone_and_mask_1px(br, a, lum, mask_row, x);
            if (a == 0) continue;
            p2_scalar_normal_px(dst_rgb_row + x * 4, dst_a_row + x, tint_lut[lum & 0xFFu], a, comp_a);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

// ============================================================================
// 2. AVX2 Normal Grayscale Plain (Animation lineart / grayscale cels)
// ============================================================================
void avx2_normal_gray_plain(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;

    const uint8_t* src_g_row   = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    const int64_t  groups   = br->width >> 3;
    const int32_t  tail_x   = static_cast<int32_t>(groups << 3);
    const uint32_t opacity  = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a   = br->composite_alpha;
    const __m128i  v_op     = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i  v_inv255 = _mm_set1_epi16(static_cast<short>(0x8081));
    const __m256i  gray_shuf = _mm256_setr_epi8(
        0, 0, 0, -1,  1, 1, 1, -1,  2, 2, 2, -1,  3, 3, 3, -1,
        4, 4, 4, -1,  5, 5, 5, -1,  6, 6, 6, -1,  7, 7, 7, -1
    );

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            if (mask_row) {
                uint64_t mk8 = 0;
                std::memcpy(&mk8, mask_row + g * 8, 8);
                if (mk8 == 0) continue;
            }

            const __m128i g8_128 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_g_row + g * 8));
            const __m256i s_bgra = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(g8_128), gray_shuf);

            alignas(8) uint8_t eff_a[8];
            if (opacity >= 256u && !mask_row) {
                std::memcpy(eff_a, &sa8, 8);
            } else {
                const __m128i raw16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a_row + g * 8)));
                __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                if (mask_row) {
                    const __m128i mk16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(mask_row + g * 8)));
                    eff16 = _mm_srli_epi16(_mm_mulhi_epu16(_mm_mullo_epi16(eff16, mk16), v_inv255), 7);
                }
                _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), _mm_packus_epi16(eff16, eff16));
            }
            p2_avx2_normal_blend_8px(s_bgra, dst_rgb_row + g * 32, dst_a_row + g * 8, eff_a, comp_a);
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            uint32_t sa = src_a_row[x];
            if (sa == 0) continue;
            sa = (sa * opacity) >> 8;
            if (mask_row) {
                const uint32_t mk = mask_row[x];
                if (mk == 0) continue;
                sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
            }
            if (sa == 0) continue;
            const uint32_t gv = src_g_row[x];
            const uint32_t bgra = gv | (gv << 8) | (gv << 16);
            p2_scalar_normal_px(dst_rgb_row + x * 4, dst_a_row + x, bgra, sa, comp_a);
        }
        src_g_row   += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

// ============================================================================
// 3. AVX2 Normal Grayscale Layer Color (Grayscale cels + Light Table / Onion Skin!)
// ============================================================================
void avx2_normal_gray_layer_color(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;

    alignas(64) uint32_t tint_lut[256];
    p2_build_tint_lut(br, tint_lut);

    const uint8_t* src_g_row   = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    const int64_t  groups      = br->width >> 3;
    const int32_t  tail_x      = static_cast<int32_t>(groups << 3);
    const uint32_t opacity     = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a      = br->composite_alpha;
    const bool     simple_gray = (br->tone_mode != 2 && br->draw_black != 0 && br->draw_white != 0 &&
                                  br->alpha_threshold_en == 0 && br->mask_threshold_en == 0);
    const __m128i  v_op        = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i  v_inv255    = _mm_set1_epi16(static_cast<short>(0x8081));

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            if (mask_row) {
                uint64_t mk8 = 0;
                std::memcpy(&mk8, mask_row + g * 8, 8);
                if (mk8 == 0) continue;
            }

            if (simple_gray) {
                const __m256i lum8   = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_g_row + g * 8)));
                const __m256i tinted = _mm256_i32gather_epi32(reinterpret_cast<const int*>(tint_lut), lum8, 4);
                const __m128i raw16  = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a_row + g * 8)));
                __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(raw16, v_op), 8);
                if (mask_row) {
                    const __m128i mk16 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(mask_row + g * 8)));
                    eff16 = _mm_srli_epi16(_mm_mulhi_epu16(_mm_mullo_epi16(eff16, mk16), v_inv255), 7);
                }
                alignas(8) uint8_t eff_a[8];
                _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), _mm_packus_epi16(eff16, eff16));
                p2_avx2_normal_blend_8px(tinted, dst_rgb_row + g * 32, dst_a_row + g * 8, eff_a, comp_a);
            } else {
                alignas(32) uint32_t tinted_arr[8];
                alignas(8)  uint8_t  eff_a[8];
                const int32_t base_x = static_cast<int32_t>(g << 3);
                for (int i = 0; i < 8; ++i) {
                    uint32_t a   = src_a_row[base_x + i];
                    uint32_t lum = src_g_row[base_x + i];
                    if (a != 0) p2_eval_tone_and_mask_1px(br, a, lum, mask_row, base_x + i);
                    eff_a[i]      = static_cast<uint8_t>(a);
                    tinted_arr[i] = tint_lut[lum & 0xFFu];
                }
                const __m256i tinted = _mm256_load_si256(reinterpret_cast<const __m256i*>(tinted_arr));
                p2_avx2_normal_blend_8px(tinted, dst_rgb_row + g * 32, dst_a_row + g * 8, eff_a, comp_a);
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            uint32_t a = src_a_row[x];
            if (a == 0) continue;
            uint32_t lum = src_g_row[x];
            p2_eval_tone_and_mask_1px(br, a, lum, mask_row, x);
            if (a == 0) continue;
            p2_scalar_normal_px(dst_rgb_row + x * 4, dst_a_row + x, tint_lut[lum & 0xFFu], a, comp_a);
        }
        src_g_row   += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

// ============================================================================
// Exact 40-bit magic reciprocal table for integer division by oa in [1..255]:
// For 0 <= num <= 8,355,840 (< 2^24) and 1 <= oa <= 255:
//   (uint64_t(num) * kRecip40[oa]) >> 40 == num / oa  (100.000% bit-exact!)
// Eliminates 26-cycle hardware DIV instructions on semi-transparent pixels!
// ============================================================================
struct Recip40Table {
    uint64_t m[256]{};
    constexpr Recip40Table() noexcept {
        m[0] = 0;
        for (uint64_t d = 1; d < 256; ++d) {
            m[d] = ((1ULL << 40) + d - 1ULL) / d;
        }
    }
};
static constexpr Recip40Table kRecip40{};

static __forceinline uint32_t p2_fast_div_u8_exact(uint32_t num, uint32_t oa) noexcept {
    return (oa != 0u) ? static_cast<uint32_t>((static_cast<uint64_t>(num) * kRecip40.m[oa]) >> 40) : 0u;
}

// ============================================================================
// 4. Copy Mode 30 Full (0x143406A0A) — contiguous & multi-core parallel memcpy!
// ============================================================================
void avx2_copy_mode30_full(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const uint8_t* src_rgb = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const size_t   a_bytes = static_cast<size_t>(br->width);
    const size_t   c_bytes = static_cast<size_t>(br->width) * static_cast<size_t>(br->dst_bpp);

    const bool a_contig = (br->src_alpha_stride == static_cast<int32_t>(a_bytes)) &&
                          (br->dst_alpha_stride == static_cast<int32_t>(a_bytes));
    const bool c_contig = (br->src_rgb_stride == static_cast<int32_t>(c_bytes)) &&
                          (br->dst_rgb_stride == static_cast<int32_t>(c_bytes));
    if (a_contig && c_contig) {
        std::memcpy(dst_a, src_a, a_bytes * static_cast<size_t>(br->height));
        std::memcpy(dst_rgb, src_rgb, c_bytes * static_cast<size_t>(br->height));
        return;
    }
    if (a_contig) {
        std::memcpy(dst_a, src_a, a_bytes * static_cast<size_t>(br->height));
        for (int32_t y = 0; y < br->height; ++y) {
            std::memcpy(dst_rgb, src_rgb, c_bytes);
            src_rgb += br->src_rgb_stride;
            dst_rgb += br->dst_rgb_stride;
        }
        return;
    }
    if (c_contig) {
        std::memcpy(dst_rgb, src_rgb, c_bytes * static_cast<size_t>(br->height));
        for (int32_t y = 0; y < br->height; ++y) {
            std::memcpy(dst_a, src_a, a_bytes);
            src_a += br->src_alpha_stride;
            dst_a += br->dst_alpha_stride;
        }
        return;
    }

    for (int32_t y = 0; y < br->height; ++y) {
        std::memcpy(dst_a, src_a, a_bytes);
        std::memcpy(dst_rgb, src_rgb, c_bytes);
        src_rgb += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
    }
}

// ============================================================================
// 5. Copy Mode 30 Blend (0x14340A600) — AVX2 masked/opacity Copy!
// ============================================================================
static __forceinline void p2_copy_blend_8px(
    const __m256i s_bgra,
    const uint8_t sa8_arr[8],
    uint8_t* __restrict dp,
    uint8_t* __restrict da_p,
    const uint16_t t_in[8],
    const uint8_t active_mask[8]
) {
    uint64_t da8 = 0;
    std::memcpy(&da8, da_p, 8);

    // Fast path 1: all 8 pixels active and dst completely transparent (da == 0) -> ZERO divisions, ZERO RGB lerp!
    uint64_t act8 = 0;
    std::memcpy(&act8, active_mask, 8);
    if (da8 == 0ULL && act8 == 0xFFFFFFFFFFFFFFFFULL) {
        const __m256i d_old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));
        const __m256i xmask = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp),
            _mm256_or_si256(_mm256_andnot_si256(xmask, s_bgra), _mm256_and_si256(xmask, d_old)));
        uint64_t sa8 = 0;
        std::memcpy(&sa8, sa8_arr, 8);
        if (sa8 == 0ULL) {
            return; // da==0 and sa==0 -> output alpha stays 0!
        }
        // Check if all 8 t_in >= 0x8000 (100% opacity copy)
        const __m128i vt = _mm_load_si128(reinterpret_cast<const __m128i*>(t_in));
        const __m128i v_full = _mm_set1_epi16(static_cast<short>(0x8000));
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(vt, v_full)) == 0xFFFF) {
            std::memcpy(da_p, sa8_arr, 8);
            return;
        }
        // Exact (sa * t + 0x4000) >> 15 in 32-bit AVX2 for all 8 pixels simultaneously!
        const __m256i v_sa32 = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa8_arr)));
        const __m256i v_t32  = _mm256_cvtepu16_epi32(vt);
        const __m256i v_res  = _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(v_sa32, v_t32), _mm256_set1_epi32(0x4000)), 15);
        const __m128i lo16   = _mm_packus_epi32(_mm256_castsi256_si128(v_res), _mm256_extracti128_si256(v_res, 1));
        const __m128i out8   = _mm_packus_epi16(lo16, lo16);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(da_p), out8);
        return;
    }

    // Fast path 2: all 8 pixels active and dst opaque (da == 255) -> ZERO divisions!
    if (da8 == 0xFFFFFFFFFFFFFFFFULL && act8 == 0xFFFFFFFFFFFFFFFFULL) {
        alignas(16) uint16_t t_clamped[8];
        bool all_full = true;
        for (int i = 0; i < 8; ++i) {
            if (t_in[i] < 0x8000u) all_full = false;
            t_clamped[i] = (t_in[i] >= 0x8000u) ? 32767u : t_in[i];
        }
        if (all_full) {
            const __m256i d_old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));
            const __m256i xmask = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dp),
                _mm256_or_si256(_mm256_andnot_si256(xmask, s_bgra), _mm256_and_si256(xmask, d_old)));
            std::memcpy(da_p, sa8_arr, 8);
            return;
        }
        p2_lerp_8px_preserve_x(s_bgra, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(t_clamped)));
        // Note: when t < 0x8000 and da == 255, CSP does NOT modify da_p!
        return;
    }

    alignas(16) uint16_t rgb_t[8];
    for (int i = 0; i < 8; ++i) {
        if (!active_mask[i]) { rgb_t[i] = 0; continue; }
        const uint32_t t = t_in[i];
        if (t >= 0x8000u) {
            da_p[i]  = sa8_arr[i];
            rgb_t[i] = 32767u;
        } else {
            const uint32_t da = da_p[i];
            if (da == 0) {
                da_p[i]  = static_cast<uint8_t>((static_cast<uint32_t>(sa8_arr[i]) * t + 0x4000u) >> 15);
                rgb_t[i] = 32767u;
            } else if (da >= 255u) {
                rgb_t[i] = static_cast<uint16_t>(t);
            } else {
                const uint32_t st = static_cast<uint32_t>(sa8_arr[i]) * t;
                const uint32_t oa = (st + (0x8000u - t) * da + 0x4000u) >> 15;
                uint32_t rt = p2_fast_div_u8_exact(st, oa);
                if (rt > 32767u) rt = 32767u;
                da_p[i]  = static_cast<uint8_t>(oa);
                rgb_t[i] = static_cast<uint16_t>(rt);
            }
        }
    }
    p2_lerp_8px_preserve_x(s_bgra, dp, _mm_load_si128(reinterpret_cast<const __m128i*>(rgb_t)));
}

static __forceinline void p2_copy_blend_1px(
    const uint8_t* sp,
    uint32_t sa,
    uint8_t* dp,
    uint8_t* da_p,
    uint32_t t
) {
    if (t >= 0x8000u) {
        *da_p = static_cast<uint8_t>(sa);
        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        return;
    }
    const uint32_t da = *da_p;
    if (da == 0) {
        *da_p = static_cast<uint8_t>((sa * t + 0x4000u) >> 15);
        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        return;
    }
    uint32_t rgb_t = t;
    if (da < 255u) {
        const uint32_t st = sa * t;
        const uint32_t oa = (st + (0x8000u - t) * da + 0x4000u) >> 15;
        rgb_t = p2_fast_div_u8_exact(st, oa);
        *da_p = static_cast<uint8_t>(oa);
    }
    const uint32_t inv = 0x8000u - rgb_t;
    dp[2] = static_cast<uint8_t>((sp[2] * rgb_t + dp[2] * inv + 0x4000u) >> 15);
    dp[1] = static_cast<uint8_t>((sp[1] * rgb_t + dp[1] * inv + 0x4000u) >> 15);
    dp[0] = static_cast<uint8_t>((sp[0] * rgb_t + dp[0] * inv + 0x4000u) >> 15);
}

void avx2_copy_mode30_blend(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;
    const uint32_t t_base      = (static_cast<uint32_t>(br->opacity) << 15) >> 8;
    const int64_t  groups      = br->width >> 3;
    const int32_t  tail_x      = static_cast<int32_t>(groups << 3);

    alignas(16) uint16_t const_t8[8];
    alignas(8)  uint8_t  all_active[8] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    for (int i = 0; i < 8; ++i) const_t8[i] = static_cast<uint16_t>(t_base);

    for (int32_t y = 0; y < br->height; ++y) {
        int64_t g = 0;
        if (mask_row) {
            const __m256i v_all_ff = _mm256_set1_epi8(static_cast<char>(0xFF));
            while (g + 4 <= groups) {
                const __m256i mk32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(mask_row + g * 8));
                if (_mm256_testz_si256(mk32, mk32)) {
                    g += 4;
                    continue;
                }
                // Fast path: all 32 mask bytes == 0xFF (solid white mask interior) -> skip 32x scalar mul!
                if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(mk32, v_all_ff)) == -1) {
                    const uint16_t t_ff = br->mask_threshold_en
                        ? ((static_cast<uint32_t>(br->mask_threshold) <= 255u) ? static_cast<uint16_t>(t_base) : 0u)
                        : static_cast<uint16_t>(t_base);
                    if (t_ff == 0u) {
                        g += 4;
                        continue;
                    }
                    if (t_ff >= 0x8000u) {
                        const __m256i xmask = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
                        for (int k = 0; k < 4; ++k, ++g) {
                            const __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
                            const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_rgb_row + g * 32));
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb_row + g * 32),
                                _mm256_or_si256(_mm256_andnot_si256(xmask, s), _mm256_and_si256(xmask, d)));
                        }
                        std::memcpy(dst_a_row + (g - 4) * 8, src_a_row + (g - 4) * 8, 32);
                        continue;
                    }
                    for (int k = 0; k < 4; ++k, ++g) {
                        const __m256i s_bgra = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
                        p2_copy_blend_8px(s_bgra, src_a_row + g * 8, dst_rgb_row + g * 32, dst_a_row + g * 8, const_t8, all_active);
                    }
                    continue;
                }
                for (int k = 0; k < 4; ++k, ++g) {
                    uint64_t mk8 = 0;
                    std::memcpy(&mk8, mask_row + g * 8, 8);
                    if (mk8 == 0) continue;

                    alignas(16) uint16_t t8[8];
                    alignas(8)  uint8_t  act8[8];
                    const uint8_t* mk_p = mask_row + g * 8;
                    for (int i = 0; i < 8; ++i) {
                        const uint32_t mk = mk_p[i];
                        if (mk == 0) {
                            act8[i] = 0;
                            t8[i]   = 0;
                        } else {
                            act8[i] = 0xFF;
                            if (br->mask_threshold_en) {
                                t8[i] = (static_cast<uint32_t>(br->mask_threshold) <= mk) ? static_cast<uint16_t>(t_base) : 0u;
                            } else {
                                t8[i] = static_cast<uint16_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
                            }
                        }
                    }
                    const __m256i s_bgra = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
                    p2_copy_blend_8px(s_bgra, src_a_row + g * 8, dst_rgb_row + g * 32, dst_a_row + g * 8, t8, act8);
                }
            }
        }
        for (; g < groups; ++g) {
            if (mask_row) {
                uint64_t mk8 = 0;
                std::memcpy(&mk8, mask_row + g * 8, 8);
                if (mk8 == 0) continue;

                alignas(16) uint16_t t8[8];
                alignas(8)  uint8_t  act8[8];
                const uint8_t* mk_p = mask_row + g * 8;
                for (int i = 0; i < 8; ++i) {
                    const uint32_t mk = mk_p[i];
                    if (mk == 0) {
                        act8[i] = 0;
                        t8[i]   = 0;
                    } else {
                        act8[i] = 0xFF;
                        if (br->mask_threshold_en) {
                            t8[i] = (static_cast<uint32_t>(br->mask_threshold) <= mk) ? static_cast<uint16_t>(t_base) : 0u;
                        } else {
                            t8[i] = static_cast<uint16_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
                        }
                    }
                }
                const __m256i s_bgra = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
                p2_copy_blend_8px(s_bgra, src_a_row + g * 8, dst_rgb_row + g * 32, dst_a_row + g * 8, t8, act8);
            } else {
                const __m256i s_bgra = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgb_row + g * 32));
                p2_copy_blend_8px(s_bgra, src_a_row + g * 8, dst_rgb_row + g * 32, dst_a_row + g * 8, const_t8, all_active);
            }
        }
        for (int32_t x = tail_x; x < br->width; ++x) {
            uint32_t t = t_base;
            if (mask_row) {
                const uint32_t mk = mask_row[x];
                if (mk == 0) continue;
                if (br->mask_threshold_en) t = (static_cast<uint32_t>(br->mask_threshold) <= mk) ? t_base : 0u;
                else t = static_cast<uint32_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
            }
            p2_copy_blend_1px(src_rgb_row + x * 4, src_a_row[x], dst_rgb_row + x * 4, dst_a_row + x, t);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

// ============================================================================
// 6. Zoomed-Out Box-Filter Downsample Helpers (step == 2, 4, general)
//    Exact match to 0x1433F38B0 (alpha) & 0x1433F76C0 (RGB)
// ============================================================================

// Downsample 16x2 source bytes -> 8 destination bytes: (a00+a01+a10+a11) >> 2
static __forceinline __m128i p2_box2x2_u8_8px(const uint8_t* r0, const uint8_t* r1) {
    const __m128i ones = _mm_set1_epi8(1);
    const __m128i s0   = _mm_maddubs_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(r0)), ones);
    const __m128i s1   = _mm_maddubs_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(r1)), ones);
    const __m128i avg  = _mm_srli_epi16(_mm_add_epi16(s0, s1), 2);
    return _mm_packus_epi16(avg, avg);
}

// Downsample 16x2 source BGRA pixels (64 bytes per row) -> 8 destination BGRA pixels (__m256i)
static __forceinline __m256i p2_box2x2_bgra_8px(const uint8_t* r0, const uint8_t* r1) {
    // Load 4 pairs from first 32 bytes and 4 pairs from second 32 bytes
    auto half4 = [](const uint8_t* a, const uint8_t* b) -> __m128i {
        // 8 source pixels = 32 bytes on row a, 32 bytes on row b -> 4 dst pixels = 16 bytes
        const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a));
        const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b));
        // Unpack bytes to u16: lo = px0..px1 (lane0) + px4..px5 (lane1), hi = px2..px3 + px6..px7
        const __m256i a_lo = _mm256_unpacklo_epi8(va, _mm256_setzero_si256());
        const __m256i a_hi = _mm256_unpackhi_epi8(va, _mm256_setzero_si256());
        const __m256i b_lo = _mm256_unpacklo_epi8(vb, _mm256_setzero_si256());
        const __m256i b_hi = _mm256_unpackhi_epi8(vb, _mm256_setzero_si256());
        const __m256i s_lo = _mm256_add_epi16(a_lo, b_lo); // [px0_rgba, px1_rgba | px4_rgba, px5_rgba]
        const __m256i s_hi = _mm256_add_epi16(a_hi, b_hi); // [px2_rgba, px3_rgba | px6_rgba, px7_rgba]
        // Sum adjacent pixels (px0+px1, px2+px3 | px4+px5, px6+px7):
        // Swap 64-bit halves inside each 128-bit lane and add!
        const __m256i p01_45 = _mm256_add_epi16(s_lo, _mm256_shuffle_epi32(s_lo, _MM_SHUFFLE(1, 0, 3, 2)));
        const __m256i p23_67 = _mm256_add_epi16(s_hi, _mm256_shuffle_epi32(s_hi, _MM_SHUFFLE(1, 0, 3, 2)));
        // Take low 64 bits of p01_45 and low 64 bits of p23_67 in each lane:
        const __m256i sum16  = _mm256_unpacklo_epi64(p01_45, p23_67); // [dst0, dst1 | dst2, dst3] in u16!
        const __m256i avg16  = _mm256_srli_epi16(sum16, 2);
        const __m128i lo128  = _mm256_castsi256_si128(avg16);
        const __m128i hi128  = _mm256_extracti128_si256(avg16, 1);
        return _mm_packus_epi16(lo128, hi128);
    };
    const __m128i d03 = half4(r0, r1);
    const __m128i d47 = half4(r0 + 32, r1 + 32);
    return _mm256_set_m128i(d47, d03);
}

static __forceinline uint32_t p2_box_u8_scalar(const uint8_t* p, int32_t stride, int32_t step, int32_t shift) {
    uint32_t sum = 0;
    for (int32_t sy = 0; sy < step; ++sy) {
        for (int32_t sx = 0; sx < step; ++sx) sum += p[sx];
        p += stride;
    }
    return sum >> shift;
}

static __forceinline uint32_t p2_box_bgra_scalar(const uint8_t* p, int32_t stride, int32_t step, int32_t shift) {
    uint32_t sr = 0, sg = 0, sb = 0;
    for (int32_t sy = 0; sy < step; ++sy) {
        const uint8_t* row = p;
        for (int32_t sx = 0; sx < step; ++sx) {
            sb += row[0]; sg += row[1]; sr += row[2];
            row += 4;
        }
        p += stride;
    }
    return ((sb >> shift) & 0xFFu) | (((sg >> shift) & 0xFFu) << 8) | (((sr >> shift) & 0xFFu) << 16);
}

// Fast 4x4 (step == 4, shift == 4) AVX2 box downsample for 1 BGRA pixel (4 rows x 4 pixels = 16 bytes/row)
static __forceinline uint32_t p2_box4x4_bgra_1px(const uint8_t* p, int32_t stride) {
    const __m128i z = _mm_setzero_si128();
    auto load_row_sum = [&](const uint8_t* row) -> __m128i {
        const __m128i v  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
        const __m128i lo = _mm_unpacklo_epi8(v, z); // px0, px1
        const __m128i hi = _mm_unpackhi_epi8(v, z); // px2, px3
        const __m128i s  = _mm_add_epi16(lo, hi);   // px0+px2, px1+px3
        return _mm_add_epi16(s, _mm_srli_si128(s, 8)); // low 64 bits = sum of all 4 pixels!
    };
    __m128i acc = _mm_add_epi16(load_row_sum(p), load_row_sum(p + stride));
    acc = _mm_add_epi16(acc, _mm_add_epi16(load_row_sum(p + 2 * stride), load_row_sum(p + 3 * stride)));
    acc = _mm_srli_epi16(acc, 4);
    const __m128i packed = _mm_packus_epi16(acc, z);
    return static_cast<uint32_t>(_mm_cvtsi128_si32(packed));
}

// Fast 4x4 (step == 4, shift == 4) AVX2 box downsample for 4 destination alpha bytes (16x4 source bytes!)
static __forceinline uint32_t p2_box4x4_u8_4px(const uint8_t* p, int32_t stride) {
    const __m128i ones = _mm_set1_epi8(1);
    auto row4 = [&](const uint8_t* r) -> __m128i {
        const __m128i s2 = _mm_maddubs_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(r)), ones); // 8 sums of 2
        return _mm_hadd_epi16(s2, s2); // low 4 u16 = 4 sums of 4!
    };
    __m128i acc = _mm_add_epi16(row4(p), row4(p + stride));
    acc = _mm_add_epi16(acc, _mm_add_epi16(row4(p + 2 * stride), row4(p + 3 * stride)));
    acc = _mm_srli_epi16(acc, 4);
    return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(acc, acc)));
}

// ============================================================================
// 6A. AVX2 Zoomed-Out Normal RGB (0x1433FED30, plain RGB, step > 1)
// ============================================================================
void avx2_normal_zoomout_rgb(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int32_t  step     = br->dst_mode;
    const int32_t  shift    = br->downsample_shift;
    const uint32_t opacity  = static_cast<uint32_t>(br->opacity);
    const int32_t  comp_a   = br->composite_alpha;
    const int32_t  dst_w    = (br->width + step - 1) / step;
    const __m128i  v_op     = _mm_set1_epi16(static_cast<short>(opacity));
    const __m128i  v_inv255 = _mm_set1_epi16(static_cast<short>(0x8081));

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    const int64_t src_rgb_step = static_cast<int64_t>(step) * br->src_rgb_stride;
    const int64_t src_a_step   = static_cast<int64_t>(step) * br->src_alpha_stride;
    const int64_t mask_step    = static_cast<int64_t>(step) * br->mask_stride;

    for (int32_t sy = 0; sy < br->height; sy += step) {
        int32_t dx = 0;
        if (step == 2 && shift == 2) {
            const int32_t vec_end = (br->width >= 16) ? ((br->width / 16) * 8) : 0;
            for (; dx < vec_end; dx += 8) {
                const int32_t sx = dx * 2;
                const __m128i sa_v = p2_box2x2_u8_8px(src_a_row + sx, src_a_row + br->src_alpha_stride + sx);
                if (_mm_cvtsi128_si64(sa_v) == 0) continue;

                alignas(8) uint8_t eff_a[8];
                if (mask_row) {
                    const __m128i mk_v = p2_box2x2_u8_8px(mask_row + sx, mask_row + br->mask_stride + sx);
                    if (_mm_cvtsi128_si64(mk_v) == 0) continue;
                    const __m128i op16  = _mm_srli_epi16(_mm_mullo_epi16(_mm_cvtepu8_epi16(sa_v), v_op), 8);
                    const __m128i mk16  = _mm_cvtepu8_epi16(mk_v);
                    const __m128i eff16 = _mm_srli_epi16(_mm_mulhi_epu16(_mm_mullo_epi16(op16, mk16), v_inv255), 7);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), _mm_packus_epi16(eff16, eff16));
                } else if (opacity >= 256u) {
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), sa_v);
                } else {
                    const __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(_mm_cvtepu8_epi16(sa_v), v_op), 8);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(eff_a), _mm_packus_epi16(eff16, eff16));
                }

                const __m256i s_bgra = p2_box2x2_bgra_8px(src_rgb_row + sx * 4, src_rgb_row + br->src_rgb_stride + sx * 4);
                p2_avx2_normal_blend_8px(s_bgra, dst_rgb_row + dx * 4, dst_a_row + dx, eff_a, comp_a);
            }
        } else if (step == 4 && shift == 4) {
            const int32_t vec_end = (br->width >= 16) ? ((br->width / 16) * 4) : 0;
            for (; dx < vec_end; dx += 4) {
                const int32_t sx = dx * 4;
                const uint32_t sa4 = p2_box4x4_u8_4px(src_a_row + sx, br->src_alpha_stride);
                if (sa4 == 0) continue;
                uint32_t mk4 = 0xFFFFFFFFu;
                if (mask_row) {
                    mk4 = p2_box4x4_u8_4px(mask_row + sx, br->mask_stride);
                    if (mk4 == 0) continue;
                }
                for (int i = 0; i < 4; ++i) {
                    uint32_t sa = (sa4 >> (i * 8)) & 0xFFu;
                    if (sa == 0) continue;
                    const uint32_t mk = (mk4 >> (i * 8)) & 0xFFu;
                    if (mask_row && mk == 0) continue;
                    sa = (sa * opacity) >> 8;
                    if (mask_row) sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
                    if (sa == 0) continue;
                    const uint32_t bgra = p2_box4x4_bgra_1px(src_rgb_row + (sx + i * 4) * 4, br->src_rgb_stride);
                    p2_scalar_normal_px(dst_rgb_row + (dx + i) * 4, dst_a_row + dx + i, bgra, sa, comp_a);
                }
            }
        }

        for (; dx < dst_w; ++dx) {
            const int32_t sx = dx * step;
            uint32_t sa = p2_box_u8_scalar(src_a_row + sx, br->src_alpha_stride, step, shift);
            if (sa == 0) continue;
            uint32_t mk = 255u;
            if (mask_row) {
                mk = p2_box_u8_scalar(mask_row + sx, br->mask_stride, step, shift);
                if (mk == 0) continue;
            }
            sa = (sa * opacity) >> 8;
            if (mask_row) sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
            if (sa == 0) continue;
            const uint32_t bgra = p2_box_bgra_scalar(src_rgb_row + sx * 4, br->src_rgb_stride, step, shift);
            p2_scalar_normal_px(dst_rgb_row + dx * 4, dst_a_row + dx, bgra, sa, comp_a);
        }

        src_rgb_row += src_rgb_step;
        src_a_row   += src_a_step;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += mask_step;
    }
}

// ============================================================================
// 6B. AVX2 Zoomed-Out Copy Mode 30 RGB (0x14340A2A0, step > 1)
// ============================================================================
void avx2_copy_mode30_zoomout_rgb(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const int32_t  step   = br->dst_mode;
    const int32_t  shift  = br->downsample_shift;
    const uint32_t t_base = (static_cast<uint32_t>(br->opacity) << 15) >> 8;
    const int32_t  dst_w  = (br->width + step - 1) / step;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    const int64_t src_rgb_step = static_cast<int64_t>(step) * br->src_rgb_stride;
    const int64_t src_a_step   = static_cast<int64_t>(step) * br->src_alpha_stride;
    const int64_t mask_step    = static_cast<int64_t>(step) * br->mask_stride;

    const uint32_t t_unmasked = static_cast<uint32_t>((static_cast<uint64_t>(255u * t_base) * 0x80808081ULL) >> 39);
    alignas(16) uint16_t const_t8[8];
    alignas(8)  uint8_t  all_active[8] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    for (int i = 0; i < 8; ++i) const_t8[i] = static_cast<uint16_t>(t_unmasked);

    for (int32_t sy = 0; sy < br->height; sy += step) {
        int32_t dx = 0;
        if (step == 2 && shift == 2) {
            const int32_t vec_end = (br->width >= 16) ? ((br->width / 16) * 8) : 0;
            for (; dx < vec_end; dx += 8) {
                const int32_t sx = dx * 2;
                alignas(8) uint8_t sa_arr[8];
                const __m128i sa_v = p2_box2x2_u8_8px(src_a_row + sx, src_a_row + br->src_alpha_stride + sx);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(sa_arr), sa_v);

                if (mask_row) {
                    const __m128i mk_v = p2_box2x2_u8_8px(mask_row + sx, mask_row + br->mask_stride + sx);
                    if (_mm_cvtsi128_si64(mk_v) == 0) continue;
                    alignas(8)  uint8_t  mk_arr[8];
                    alignas(16) uint16_t t8[8];
                    alignas(8)  uint8_t  act8[8];
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(mk_arr), mk_v);
                    for (int i = 0; i < 8; ++i) {
                        if (mk_arr[i] == 0) { act8[i] = 0; t8[i] = 0; }
                        else {
                            act8[i] = 0xFF;
                            t8[i]   = static_cast<uint16_t>((static_cast<uint64_t>(mk_arr[i] * t_base) * 0x80808081ULL) >> 39);
                        }
                    }
                    const __m256i s_bgra = p2_box2x2_bgra_8px(src_rgb_row + sx * 4, src_rgb_row + br->src_rgb_stride + sx * 4);
                    p2_copy_blend_8px(s_bgra, sa_arr, dst_rgb_row + dx * 4, dst_a_row + dx, t8, act8);
                } else {
                    const __m256i s_bgra = p2_box2x2_bgra_8px(src_rgb_row + sx * 4, src_rgb_row + br->src_rgb_stride + sx * 4);
                    p2_copy_blend_8px(s_bgra, sa_arr, dst_rgb_row + dx * 4, dst_a_row + dx, const_t8, all_active);
                }
            }
        } else if (step == 4 && shift == 4) {
            const int32_t vec_end = (br->width >= 16) ? ((br->width / 16) * 4) : 0;
            for (; dx < vec_end; dx += 4) {
                const int32_t sx = dx * 4;
                uint32_t mk4 = 0xFFFFFFFFu;
                if (mask_row) {
                    mk4 = p2_box4x4_u8_4px(mask_row + sx, br->mask_stride);
                    if (mk4 == 0) continue;
                }
                const uint32_t sa4 = p2_box4x4_u8_4px(src_a_row + sx, br->src_alpha_stride);
                for (int i = 0; i < 4; ++i) {
                    const uint32_t mk = (mk4 >> (i * 8)) & 0xFFu;
                    if (mask_row && mk == 0) continue;
                    const uint32_t sa = (sa4 >> (i * 8)) & 0xFFu;
                    const uint32_t t  = static_cast<uint32_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
                    const uint32_t bgra = p2_box4x4_bgra_1px(src_rgb_row + (sx + i * 4) * 4, br->src_rgb_stride);
                    const uint8_t  sp[4] = {
                        static_cast<uint8_t>(bgra & 0xFFu),
                        static_cast<uint8_t>((bgra >> 8) & 0xFFu),
                        static_cast<uint8_t>((bgra >> 16) & 0xFFu),
                        0
                    };
                    p2_copy_blend_1px(sp, sa, dst_rgb_row + (dx + i) * 4, dst_a_row + dx + i, t);
                }
            }
        }

        for (; dx < dst_w; ++dx) {
            const int32_t sx = dx * step;
            uint32_t mk = 255u;
            if (mask_row) {
                mk = p2_box_u8_scalar(mask_row + sx, br->mask_stride, step, shift);
                if (mk == 0) continue;
            }
            const uint32_t sa = p2_box_u8_scalar(src_a_row + sx, br->src_alpha_stride, step, shift);
            const uint32_t t  = static_cast<uint32_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
            const uint32_t bgra = p2_box_bgra_scalar(src_rgb_row + sx * 4, br->src_rgb_stride, step, shift);
            const uint8_t  sp[4] = {
                static_cast<uint8_t>(bgra & 0xFFu),
                static_cast<uint8_t>((bgra >> 8) & 0xFFu),
                static_cast<uint8_t>((bgra >> 16) & 0xFFu),
                0
            };
            p2_copy_blend_1px(sp, sa, dst_rgb_row + dx * 4, dst_a_row + dx, t);
        }

        src_rgb_row += src_rgb_step;
        src_a_row   += src_a_step;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += mask_step;
    }
}

// ============================================================================
// 7. AVX2 Normal Alpha-Only (dst_format_flags == 1, 0x1433F65A0) — 16 px/iter!
// ============================================================================
void avx2_normal_alpha_only(PWBlockRender* br) {
    if (br->height <= 0 || br->width <= 0) return;
    const uint8_t* src_a_row = br->src_alpha;
    uint8_t*       dst_a_row = br->dst_alpha;
    const uint32_t op        = static_cast<uint32_t>(br->opacity);
    const int32_t  vec_end   = br->width & ~15;

    const __m256i v_op     = _mm256_set1_epi16(static_cast<short>(op));
    const __m256i v_255    = _mm256_set1_epi16(255);
    const __m256i v_127    = _mm256_set1_epi16(127);
    const __m256i v_inv255 = _mm256_set1_epi16(static_cast<short>(0x8081));

    for (int32_t y = 0; y < br->height; ++y) {
        int32_t x = 0;
        for (; x < vec_end; x += 16) {
            const __m128i sa8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_a_row + x));
            if (_mm_testz_si128(sa8, sa8)) continue;

            const __m256i sa16 = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_cvtepu8_epi16(sa8), v_op), 8);
            const __m128i da8  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst_a_row + x));
            const __m256i da16 = _mm256_cvtepu8_epi16(da8);

            // (255 - da) * sa + 127 <= 255*255 + 127 = 65152 < 65536 -> fits in uint16_t!
            const __m256i num  = _mm256_add_epi16(_mm256_mullo_epi16(_mm256_sub_epi16(v_255, da16), sa16), v_127);
            const __m256i add  = _mm256_srli_epi16(_mm256_mulhi_epu16(num, v_inv255), 7);
            const __m256i oa16 = _mm256_add_epi16(da16, add);

            const __m128i lo = _mm256_castsi256_si128(oa16);
            const __m128i hi = _mm256_extracti128_si256(oa16, 1);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_a_row + x), _mm_packus_epi16(lo, hi));
        }
        for (; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) continue;
            const uint32_t sa = (raw_sa * op) >> 8;
            const uint32_t da = dst_a_row[x];
            const uint32_t oa = da + static_cast<uint32_t>((static_cast<uint64_t>((255u - da) * sa + 127u) * 0x80808081ULL) >> 39);
            dst_a_row[x] = static_cast<uint8_t>(oa);
        }
        src_a_row += br->src_alpha_stride;
        dst_a_row += br->dst_alpha_stride;
    }
}

// ============================================================================
// AVX2 Accelerated Normal Alpha-Only -> BGRX RGB (0x1433FFAC0, src_fmt=0x1)
// Exact bit-for-bit parity with ref_alpha_only_to_rgb!
// Fast-skips 32 zero-alpha pixels in 2 instructions and vectorizes 8-pixel
// opaque/full-dst-alpha blends via AVX2 (eliminates 91,878+ stock fallbacks!).
// ============================================================================
void avx2_alpha_only_to_rgb(PWBlockRender* br) {
    const uint8_t* src_a = br->src_alpha;
    uint8_t*       dst_c = br->dst_rgb;
    uint8_t*       dst_a = br->dst_alpha;
    const int32_t  w     = br->width;
    const int32_t  h     = br->height;
    const uint32_t op    = static_cast<uint32_t>(br->opacity);
    const bool write_a   = (br->composite_alpha != 0);
    const bool use_thr   = (br->alpha_threshold_en != 0);
    const uint32_t thr   = static_cast<uint32_t>(br->alpha_threshold);
    const uint32_t sr    = static_cast<uint32_t>(br->sub_color[0] & 0xFF);
    const uint32_t sg    = static_cast<uint32_t>(br->sub_color[1] & 0xFF);
    const uint32_t sb    = static_cast<uint32_t>(br->sub_color[2] & 0xFF);

    const __m256i v_op    = _mm256_set1_epi32(static_cast<int>(op));
    const __m256i v_101   = _mm256_set1_epi32(0x101);
    const __m256i v_1     = _mm256_set1_epi32(1);
    const __m256i v_8000  = _mm256_set1_epi32(0x8000);
    const __m256i v_4000  = _mm256_set1_epi32(0x4000);
    const __m256i v_ff    = _mm256_set1_epi32(0xFF);
    const __m256i v_sb    = _mm256_set1_epi32(static_cast<int>(sb));
    const __m256i v_sg    = _mm256_set1_epi32(static_cast<int>(sg));
    const __m256i v_sr    = _mm256_set1_epi32(static_cast<int>(sr));
    const __m256i v_solid = _mm256_set1_epi32(static_cast<int>(sb | (sg << 8) | (sr << 16)));
    const __m256i v_keepx = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

    auto do_scalar_px = [&](int32_t x) noexcept {
        const uint32_t raw_sa = src_a[x];
        if (raw_sa == 0) return;
        uint32_t eff = (raw_sa * op) >> 8;
        if (use_thr) eff = (eff >= thr) ? 255u : 0u;
        uint8_t* dp = dst_c + static_cast<size_t>(x) * 4u;
        if (eff >= 255u) {
            if (write_a) dst_a[x] = static_cast<uint8_t>(eff);
            dp[0] = static_cast<uint8_t>(sb);
            dp[1] = static_cast<uint8_t>(sg);
            dp[2] = static_cast<uint8_t>(sr);
        } else {
            const uint32_t da = dst_a[x];
            if (da == 0) {
                if (write_a) {
                    dst_a[x] = static_cast<uint8_t>(eff);
                    dp[0] = static_cast<uint8_t>(sb);
                    dp[1] = static_cast<uint8_t>(sg);
                    dp[2] = static_cast<uint8_t>(sr);
                }
            } else {
                uint32_t t = (eff * 0x101u + 1u) >> 1;
                if (write_a && da < 255u) {
                    const uint32_t num = t * 255u;
                    const uint32_t oa  = ((0x8000u - t) * da + num) >> 15;
                    dst_a[x] = static_cast<uint8_t>(oa);
                    t = p2_fast_div_u8_exact(num, oa);
                }
                const uint32_t inv = 0x8000u - t;
                dp[0] = static_cast<uint8_t>((dp[0] * inv + sb * t + 0x4000u) >> 15);
                dp[1] = static_cast<uint8_t>((dp[1] * inv + sg * t + 0x4000u) >> 15);
                dp[2] = static_cast<uint8_t>((dp[2] * inv + sr * t + 0x4000u) >> 15);
            }
        }
    };

    for (int32_t y = 0; y < h; ++y) {
        int32_t x = 0;
        while (x + 32 <= w) {
            const __m256i sa32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a + x));
            if (_mm256_testz_si256(sa32, sa32)) {
                x += 32;
                continue;
            }
            // Fast-path: all 32 pixels opaque (sa == 0xFF) at 100% opacity (op >= 256, !use_thr)
            if (!use_thr && op >= 256u &&
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, _mm256_set1_epi8(-1))) == -1) {
                if (write_a) {
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_a + x), _mm256_set1_epi8(-1));
                }
                for (int k = 0; k < 4; ++k) {
                    auto* dp32 = reinterpret_cast<__m256i*>(dst_c + static_cast<size_t>(x + k * 8) * 4u);
                    const __m256i cur = _mm256_loadu_si256(dp32);
                    _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_and_si256(cur, v_keepx), v_solid));
                }
                x += 32;
                continue;
            }

            // Process 4 chunks of 8 pixels
            for (int k = 0; k < 4; ++k, x += 8) {
                uint64_t sa8_bits = 0;
                std::memcpy(&sa8_bits, src_a + x, 8);
                if (sa8_bits == 0ULL) continue;

                // Fast AVX2 8-pixel blend when !use_thr and all 8 dst_a == 0xFF (most common over Paper!)
                // or all 8 dst_a == 0x00 (most common inside transparent Animation Folders!)
                uint64_t da8_bits = 0;
                std::memcpy(&da8_bits, dst_a + x, 8);
                if (!use_thr && da8_bits == 0ULL) {
                    if (!write_a && op < 256u) continue; // da==0, !write_a, max eff <= 254 -> exact no-op!
                    const __m128i sa8    = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a + x));
                    const __m256i sa_i32 = _mm256_cvtepu8_epi32(sa8);
                    const __m256i eff    = (op == 256u)
                        ? sa_i32
                        : _mm256_srli_epi32(_mm256_mullo_epi32(sa_i32, v_op), 8);
                    if (write_a) {
                        // Pack 8x eff (0..255) -> 8x uint8 and store to dst_a + x (where raw_sa==0 -> eff==0 == dst_a==0!)
                        const __m128i e_lo = _mm256_castsi256_si128(eff);
                        const __m128i e_hi = _mm256_extracti128_si256(eff, 1);
                        const __m128i e_u8 = _mm_packus_epi16(_mm_packus_epi32(e_lo, e_hi), _mm_setzero_si128());
                        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst_a + x), e_u8);
                    }
                    // Paint BGR with v_solid (preserving X):
                    //   write_a==true  -> paint wherever raw_sa != 0
                    //   write_a==false -> paint ONLY wherever eff >= 255 (matches ref_alpha_only_to_rgb!)
                    const __m256i paint_mask = write_a
                        ? _mm256_cmpgt_epi32(sa_i32, _mm256_setzero_si256())
                        : _mm256_cmpgt_epi32(eff, _mm256_set1_epi32(254));
                    auto* dp32 = reinterpret_cast<__m256i*>(dst_c + static_cast<size_t>(x) * 4u);
                    const __m256i cur     = _mm256_loadu_si256(dp32);
                    const __m256i painted = _mm256_or_si256(_mm256_and_si256(cur, v_keepx), v_solid);
                    _mm256_storeu_si256(dp32, _mm256_blendv_epi8(cur, painted, paint_mask));
                } else if (!use_thr && da8_bits == 0xFFFFFFFFFFFFFFFFULL) {
                    const __m128i sa8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a + x));
                    __m128i eff8 = sa8;
                    if (op < 256u) {
                        const __m128i eff16 = _mm_srli_epi16(_mm_mullo_epi16(_mm_cvtepu8_epi16(sa8), _mm_set1_epi16(static_cast<short>(op))), 8);
                        eff8 = _mm_packus_epi16(eff16, eff16);
                    }
                    // Clamp t_q15 = 0x8000 -> 32767 (exact for all 8-bit s, d in [0..255]: ((s-d)*32767 + 16384)>>15 == s-d!)
                    const __m128i t8_raw = p2_t_q15_from_8u8(eff8);
                    const __m128i t8_vec = _mm_min_epu16(t8_raw, _mm_set1_epi16(32767));
                    p2_lerp_8px_preserve_x(v_solid, dst_c + static_cast<size_t>(x) * 4u, t8_vec);
                } else {
                    for (int j = 0; j < 8; ++j) {
                        do_scalar_px(x + j);
                    }
                }
            }
        }
        for (; x < w; ++x) {
            do_scalar_px(x);
        }
        src_a += br->src_alpha_stride;
        dst_c += br->dst_rgb_stride;
        dst_a += br->dst_alpha_stride;
    }
}

// ============================================================================
// Engine 1v3b: AVX2 Alpha-Only -> 32-bit BGRX in Behind mode (bmode == 29)
// Exact bit-for-bit parity with ref_alpha_only_to_rgb_behind / CSP 0x143485F10!
// Accelerates Smart Fill CommitFill (mode 29) by ~30x over CSP's scalar path!
// ============================================================================
void avx2_alpha_only_to_rgb_behind(PWBlockRender* br) {
    const uint8_t* src_a = br->src_alpha;
    uint8_t*       dst_c = br->dst_rgb;
    uint8_t*       dst_a = br->dst_alpha;
    const int32_t  w     = br->width;
    const int32_t  h     = br->height;
    const uint32_t op    = static_cast<uint32_t>(br->opacity);
    const bool write_a   = (br->composite_alpha != 0);
    const bool use_thr   = (br->alpha_threshold_en != 0);
    const uint32_t thr   = static_cast<uint32_t>(br->alpha_threshold);
    const uint32_t sr    = static_cast<uint32_t>(br->sub_color[0] & 0xFF);
    const uint32_t sg    = static_cast<uint32_t>(br->sub_color[1] & 0xFF);
    const uint32_t sb    = static_cast<uint32_t>(br->sub_color[2] & 0xFF);

    const __m256i v_op    = _mm256_set1_epi32(static_cast<int>(op));
    const __m256i v_solid = _mm256_set1_epi32(static_cast<int>(sb | (sg << 8) | (sr << 16)));
    const __m256i v_keepx = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    const __m256i v_ff8   = _mm256_set1_epi8(-1);

    auto do_scalar_px = [&](int32_t x) noexcept {
        const uint32_t raw_sa = src_a[x];
        if (raw_sa == 0) return;
        uint32_t eff = (raw_sa * op) >> 8;
        if (use_thr) eff = (eff >= thr) ? 255u : 0u;
        const uint32_t da = dst_a[x];
        if (da >= 255u) return;
        uint8_t* dp = dst_c + static_cast<size_t>(x) * 4u;
        if (eff == 0u) {
            if (!write_a) {
                dp[0] = static_cast<uint8_t>(sb);
                dp[1] = static_cast<uint8_t>(sg);
                dp[2] = static_cast<uint8_t>(sr);
            }
            return;
        }
        uint32_t t = (da * 0x101u + 1u) >> 1;
        uint32_t out_a = eff;
        if (write_a && eff < 255u) {
            const uint32_t num = t * 255u;
            const uint32_t oa  = ((0x8000u - t) * eff + num) >> 15;
            out_a = oa;
            t = p2_fast_div_u8_exact(num, oa);
        }
        const uint32_t inv = 0x8000u - t;
        dp[0] = static_cast<uint8_t>((dp[0] * t + sb * inv + 0x4000u) >> 15);
        dp[1] = static_cast<uint8_t>((dp[1] * t + sg * inv + 0x4000u) >> 15);
        dp[2] = static_cast<uint8_t>((dp[2] * t + sr * inv + 0x4000u) >> 15);
        if (write_a) dst_a[x] = static_cast<uint8_t>(out_a);
    };

    for (int32_t y = 0; y < h; ++y) {
        int32_t x = 0;
        while (x + 32 <= w) {
            const __m256i sa32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_a + x));
            if (_mm256_testz_si256(sa32, sa32)) {
                x += 32;
                continue;
            }
            const __m256i da32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_a + x));
            // Fast-skip 32 opaque dst pixels (solid lineart / already filled) in 2 instructions!
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(da32, v_ff8)) == -1) {
                x += 32;
                continue;
            }
            // Fast-path: all 32 dst pixels are transparent (da == 0) & all 32 src pixels opaque (sa == 0xFF) @ 100% op!
            if (!use_thr && op >= 256u && _mm256_testz_si256(da32, da32) &&
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(sa32, v_ff8)) == -1) {
                if (write_a) {
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_a + x), v_ff8);
                }
                for (int k = 0; k < 4; ++k) {
                    auto* dp32 = reinterpret_cast<__m256i*>(dst_c + static_cast<size_t>(x + k * 8) * 4u);
                    const __m256i cur = _mm256_loadu_si256(dp32);
                    _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_and_si256(cur, v_keepx), v_solid));
                }
                x += 32;
                continue;
            }

            // Process 4 chunks of 8 pixels
            for (int k = 0; k < 4; ++k, x += 8) {
                uint64_t sa8_bits = 0, da8_bits = 0;
                std::memcpy(&sa8_bits, src_a + x, 8);
                if (sa8_bits == 0ULL) continue;
                std::memcpy(&da8_bits, dst_a + x, 8);
                if (da8_bits == 0xFFFFFFFFFFFFFFFFULL) continue;

                if (!use_thr && da8_bits == 0ULL) {
                    const __m128i sa8    = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src_a + x));
                    const __m256i sa_i32 = _mm256_cvtepu8_epi32(sa8);
                    const __m256i eff    = (op == 256u)
                        ? sa_i32
                        : _mm256_srli_epi32(_mm256_mullo_epi32(sa_i32, v_op), 8);
                    if (write_a) {
                        const __m128i e_lo = _mm256_castsi256_si128(eff);
                        const __m128i e_hi = _mm256_extracti128_si256(eff, 1);
                        const __m128i e_u8 = _mm_packus_epi16(_mm_packus_epi32(e_lo, e_hi), _mm_setzero_si128());
                        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst_a + x), e_u8);
                    }
                    // When da==0: write_a -> paint where eff > 0; !write_a -> paint where raw_sa > 0!
                    const __m256i paint_mask = write_a
                        ? _mm256_cmpgt_epi32(eff, _mm256_setzero_si256())
                        : _mm256_cmpgt_epi32(sa_i32, _mm256_setzero_si256());
                    auto* dp32 = reinterpret_cast<__m256i*>(dst_c + static_cast<size_t>(x) * 4u);
                    const __m256i cur     = _mm256_loadu_si256(dp32);
                    const __m256i painted = _mm256_or_si256(_mm256_and_si256(cur, v_keepx), v_solid);
                    _mm256_storeu_si256(dp32, _mm256_blendv_epi8(cur, painted, paint_mask));
                } else {
                    for (int j = 0; j < 8; ++j) {
                        do_scalar_px(x + j);
                    }
                }
            }
        }
        for (; x < w; ++x) {
            do_scalar_px(x);
        }
        src_a += br->src_alpha_stride;
        dst_c += br->dst_rgb_stride;
        dst_a += br->dst_alpha_stride;
    }
}

} // namespace csp_turbo
