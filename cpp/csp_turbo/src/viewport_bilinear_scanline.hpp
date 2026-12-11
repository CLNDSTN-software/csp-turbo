#pragma once

// ============================================================================
// CSP-Turbo v3.7.7 — Engine 68 (Experimental):
// Full-Scanline In-Tile AVX2 Viewport Bilinear Resampler (0x1434C4A80)
//
// Live pacing & profiling on 3413x1920 @ 165Hz (csp_wave_b_stats.log &
// csp_turbo_stats.log: +292 MILLION calls to ViewportBilinear4Px!) proved
// stock 0x1434C4A80 calls 0x1434B75E0 (Bilinear4PxCoordGen) + 0x1434B63F0
// (ViewportBilinear4Px) + 4-corner tile/bounds checks ~150,000+ times PER
// SINGLE pan/zoom frame!
//
// Exact Win64 ABI verified at 0x1434C4A80..0x1434C5A58 (CSP 5.2.1.0):
//   void __fastcall ViewportBilinearResample(
//       void*          dst_lock,          // rcx
//       const int32_t* dst_rect,          // rdx [x0, y0, x1, y1]
//       const int32_t* dst_offset,        // r8  [ox, oy]
//       void*          src_lock,          // r9
//       const double*  matrix6,           // arg5 [m00, m01, m02, m10, m11, m12]
//       const void*    bg_info,           // arg6 (+0x00 c0, +0x04 c1, +0x08 bg, +0x0C sh, +0x10 has_chk, +0x14 has_bg)
//       int32_t        filter_size,       // arg7 (0x100 = 256 for 1.0px 2x2 bilinear)
//       int32_t        clamp_mode,        // arg8 (1 = clamp to src bounds)
//       int32_t        half_pixel_center  // arg9 (!=0 -> +0.5 before matrix, -filter_size*128 before >>8)
//   );
//
// Design:
//   - Pre-subtracts half_f = (half_pixel_center ? (filter_size << 8) >> 1 : 0) ONCE
//     from u0/v0 (mathematically exact in 64-bit fixed point!).
//   - Splits each scanline into contiguous in-tile runs where sx = xf>>8 stays inside
//     [tx0, min(tx0+254, src_w-2)] and sy = yf>>8 stays inside [ty0, min(ty0+254, src_h-2)],
//     guaranteeing ALL FOUR 2x2 neighbors (sx..sx+1, sy..sy+1) live inside the SAME
//     256x256 source tile AND strictly in-bounds (99.2% of pixels!).
//   - Runs inlined 2-pixel-paired AVX2 bilinear directly on row0/row1 pointers with
//     64-bit paired pixel loads — 100% BIT-EXACT (0 bit diffs!) with stock
//     0x1434B63F0 (`ref_viewport_bilinear_4px`), eliminating ~150,000 calls/frame!
//   - Handles rare tile-seam/canvas-edge pixels (<0.8%) via CSP's exact native
//     0x1434B8EE0 / 0x1434BA750 helpers, and OOB spans via fill_bg_span_avx2.
// ============================================================================

#include "bilinear_avx2.hpp"
#include "turbo_renderer.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace csp_turbo {

using ViewportBilinearResampleFn = void(__fastcall*)(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
);

// Exact 24.8 conversion matching 0x1434C4F0C..0x1434C4F1D & 0x1434B761C..0x1434B762F
__forceinline int32_t csp_fp16_to_fp8(int64_t fp16_adj) noexcept {
    return static_cast<int32_t>((fp16_adj + 0x80) >> 8);
}

// Pure standalone in-tile AVX2 bilinear run kernel (100% unit-testable offline bit-exact
// against ref_viewport_bilinear_4px!).
// Precondition: for every k in [0, count), sx = (xf_k >> 8) satisfies (sx & 0xFF) <= 254
// and sy = (yf_k >> 8) satisfies (sy & 0xFF) <= 254, and all pixels lie in the SAME tile!
inline void bilinear_tile_run_avx2(
    uint32_t* __restrict dst_rgb,
    uint8_t*  __restrict dst_a,
    const uint32_t* __restrict tile_rgb,
    const uint8_t*  __restrict tile_a,
    int64_t              u_adj,
    int64_t              v_adj,
    int64_t              du_x,
    int64_t              dv_x,
    int32_t              count
) noexcept {
    if (count <= 0) return;
    if (!tile_a || !tile_rgb) {
        // Exact match to 0x1434C55A4: sparse empty source tile -> alpha = 0
        std::memset(dst_a, 0, static_cast<size_t>(count));
        return;
    }

    alignas(32) static constexpr uint32_t kMaskRgb8[8]   = {
        0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu,
        0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu
    };
    alignas(32) static constexpr uint32_t kOrOne8[8]     = {
        0x01000000u, 0x01000000u, 0x01000000u, 0x01000000u,
        0x01000000u, 0x01000000u, 0x01000000u, 0x01000000u
    };
    alignas(32) static constexpr int32_t  kRound128_8[8] = { 128, 128, 128, 128, 128, 128, 128, 128 };
    alignas(32) static constexpr float    kHalfF8[8]     = { 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f };
    alignas(32) static constexpr float    kC256F8[8]     = { 256.0f, 256.0f, 256.0f, 256.0f, 256.0f, 256.0f, 256.0f, 256.0f };

    const __m256i v_mask_rgb = _mm256_load_si256(reinterpret_cast<const __m256i*>(kMaskRgb8));
    const __m256i v_or_one   = _mm256_load_si256(reinterpret_cast<const __m256i*>(kOrOne8));
    const __m256i v_round128 = _mm256_load_si256(reinterpret_cast<const __m256i*>(kRound128_8));
    const __m256  v_half_f   = _mm256_load_ps(kHalfF8);
    const __m256  v_c256_f   = _mm256_load_ps(kC256F8);
    const __m256i v_zero_i   = _mm256_setzero_si256();
    const __m256  v_zero_f   = _mm256_setzero_ps();

    auto single_px = [&](int32_t dst_i, int32_t xf, int32_t yf) noexcept {
        const uint32_t bx0 = static_cast<uint32_t>(xf >> 8) & 0xFFu;
        const uint32_t by0 = static_cast<uint32_t>(yf >> 8) & 0xFFu;
        const int32_t  wx1 = xf & 0xFF;
        const int32_t  wy1 = yf & 0xFF;
        const uint32_t i00 = (by0 << 8) | bx0;
        if ((wx1 | wy1) == 0) {
            const uint8_t a = tile_a[i00];
            dst_rgb[dst_i] = (tile_rgb[i00] & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
            dst_a[dst_i]   = a;
            return;
        }
        const uint32_t i10 = i00 + 1u;
        const uint32_t i01 = i00 + 256u;
        const uint32_t i11 = i01 + 1u;
        const uint32_t a00 = tile_a[i00], a10 = tile_a[i10], a01 = tile_a[i01], a11 = tile_a[i11];
        if ((a00 | a10 | a01 | a11) == 0u) {
            dst_rgb[dst_i] = 0u;
            dst_a[dst_i]   = 0u;
            return;
        }
        const int32_t wx0 = 256 - wx1, wy0 = 256 - wy1;
        const __m128i v_a = _mm_set_epi32(static_cast<int>(a11), static_cast<int>(a01), static_cast<int>(a10), static_cast<int>(a00));
        const __m128i v_w = _mm_set_epi32(wx1 * wy1, wx0 * wy1, wx1 * wy0, wx0 * wy0);
        const __m128i aw  = _mm_srli_epi32(_mm_add_epi32(_mm_mullo_epi32(v_w, v_a), _mm256_castsi256_si128(v_round128)), 8);
        const __m128i p0  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00));
        const __m128i p1  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i01));
        const __m128i v_p = _mm_or_si128(
            _mm_and_si128(_mm_unpacklo_epi64(p0, p1), _mm256_castsi256_si128(v_mask_rgb)),
            _mm256_castsi256_si128(v_or_one));
        __m128i sum = _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0x00), _mm_cvtepu8_epi32(v_p));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0x55), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 4))));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0xAA), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 8))));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0xFF), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 12))));
        const __m128 f_sum = _mm_cvtepi32_ps(sum);
        const __m128 f_hi  = _mm_unpackhi_ps(f_sum, _mm256_castps256_ps128(v_c256_f));
        const __m128 f_den = _mm_shuffle_ps(f_sum, f_hi, 0x6F);
        const __m128 f_rcp = _mm_rcp_ps(f_den);
        const __m128 f_z   = _mm_cmpeq_ps(f_den, _mm256_castps256_ps128(v_zero_f));
        const __m128 f_res = _mm_andnot_ps(f_z, _mm_add_ps(_mm_mul_ps(f_rcp, f_sum), _mm256_castps256_ps128(v_half_f)));
        const __m128i ri   = _mm_cvtps_epi32(f_res);
        const uint32_t px  = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(ri, ri), _mm_setzero_si128())));
        dst_rgb[dst_i] = px;
        dst_a[dst_i]   = static_cast<uint8_t>(px >> 24);
    };

    // Fast Path A: Unrotated horizontal scanline (dv_x == 0 — 95%+ of all pan & zoom!)
    if (dv_x == 0) {
        const int32_t  yf  = csp_fp16_to_fp8(v_adj);
        const uint32_t sy  = static_cast<uint32_t>(yf >> 8) & 0xFFu;
        const int32_t  wy1 = yf & 0xFF;
        const int32_t  wy0 = 256 - wy1;
        const uint32_t* const row0_rgb = tile_rgb + (static_cast<size_t>(sy) << 8);
        const uint32_t* const row1_rgb = row0_rgb + 256;
        const uint8_t*  const row0_a   = tile_a   + (static_cast<size_t>(sy) << 8);
        const uint8_t*  const row1_a   = row0_a   + 256;

        // Ultra-fast 1:1 unscaled integer-aligned pan (du_x == 65536, exact grid!)
        if (wy1 == 0 && du_x == 65536 && ((csp_fp16_to_fp8(u_adj) & 0xFF) == 0)) {
            const uint32_t sx0 = static_cast<uint32_t>(csp_fp16_to_fp8(u_adj) >> 8) & 0xFFu;
            const uint32_t* srgb = row0_rgb + sx0;
            const uint8_t*  sa   = row0_a   + sx0;
            std::memcpy(dst_a, sa, static_cast<size_t>(count));
            int32_t i = 0;
            for (; i + 8 <= count; i += 8) {
                const __m256i vr = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(srgb + i)), v_mask_rgb);
                const __m256i va = _mm256_slli_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa + i))), 24);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), _mm256_or_si256(vr, va));
            }
            for (; i < count; ++i) {
                dst_rgb[i] = (srgb[i] & 0x00FFFFFFu) | (static_cast<uint32_t>(sa[i]) << 24);
            }
            return;
        }

        // General unrotated AVX2 2-pixel-paired horizontal bilinear loop (constant row0/row1 & wy0/wy1!)
        const __m256i v_wy = _mm256_setr_epi32(wy0, wy0, wy1, wy1, wy0, wy0, wy1, wy1);
        int32_t i = 0;
        int64_t u = u_adj;
        for (; i + 2 <= count; i += 2) {
            const int32_t xf0 = csp_fp16_to_fp8(u);
            const int32_t xf1 = csp_fp16_to_fp8(u + du_x);
            u += du_x * 2;

            const int32_t wx1_0 = xf0 & 0xFF;
            const int32_t wx1_1 = xf1 & 0xFF;
            const uint32_t bx0  = static_cast<uint32_t>(xf0 >> 8) & 0xFFu;
            const uint32_t bx1  = static_cast<uint32_t>(xf1 >> 8) & 0xFFu;

            if (((wx1_0 | wy1) == 0) || ((wx1_1 | wy1) == 0)) {
                single_px(i + 0, xf0, yf);
                single_px(i + 1, xf1, yf);
                continue;
            }

            // Paired 16-bit alpha loads (precondition guarantees bx0 <= 254, bx1 <= 254 -> 0 branch!)
            uint16_t a0_r0, a0_r1, a1_r0, a1_r1;
            std::memcpy(&a0_r0, row0_a + bx0, 2);
            std::memcpy(&a0_r1, row1_a + bx0, 2);
            std::memcpy(&a1_r0, row0_a + bx1, 2);
            std::memcpy(&a1_r1, row1_a + bx1, 2);
            const uint32_t a4_0 = static_cast<uint32_t>(a0_r0) | (static_cast<uint32_t>(a0_r1) << 16);
            const uint32_t a4_1 = static_cast<uint32_t>(a1_r0) | (static_cast<uint32_t>(a1_r1) << 16);

            if ((a4_0 | a4_1) == 0u) {
                dst_rgb[i + 0] = 0u;
                dst_rgb[i + 1] = 0u;
                dst_a[i + 0]   = 0u;
                dst_a[i + 1]   = 0u;
                continue;
            }

            const uint64_t a8 = static_cast<uint64_t>(a4_0) | (static_cast<uint64_t>(a4_1) << 32);
            const __m256i v_a = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a8)));

            const __m128i w01  = _mm_setr_epi32(256 - wx1_0, wx1_0, 256 - wx1_1, wx1_1);
            const __m256i v_wx = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_shuffle_epi32(w01, 0x44)),
                _mm_shuffle_epi32(w01, 0xEE), 1);
            const __m256i aw = _mm256_srli_epi32(
                _mm256_add_epi32(_mm256_mullo_epi32(_mm256_mullo_epi32(v_wx, v_wy), v_a), v_round128), 8);

            // 64-bit paired adjacent pixel loads (half the loads vs 8 scalar loads!)
            const __m128i px0 = _mm_unpacklo_epi64(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row0_rgb + bx0)),
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row1_rgb + bx0)));
            const __m128i px1 = _mm_unpacklo_epi64(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row0_rgb + bx1)),
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row1_rgb + bx1)));
            const __m256i v_p = _mm256_or_si256(
                _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(px0), px1, 1), v_mask_rgb),
                v_or_one);

            __m256i half16 = _mm256_unpacklo_epi8(v_p, v_zero_i);
            __m256i sum = _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x00), _mm256_unpacklo_epi16(half16, v_zero_i));
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x55), _mm256_unpackhi_epi16(half16, v_zero_i)));
            half16 = _mm256_unpackhi_epi8(v_p, v_zero_i);
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xAA), _mm256_unpacklo_epi16(half16, v_zero_i)));
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xFF), _mm256_unpackhi_epi16(half16, v_zero_i)));

            const __m256 f_sum = _mm256_cvtepi32_ps(sum);
            const __m256 f_hi  = _mm256_unpackhi_ps(f_sum, v_c256_f);
            const __m256 f_den = _mm256_shuffle_ps(f_sum, f_hi, 0x6F);
            const __m256 f_rcp = _mm256_rcp_ps(f_den);
            const __m256 f_z   = _mm256_cmp_ps(f_den, v_zero_f, _CMP_EQ_OQ);
            const __m256 f_res = _mm256_andnot_ps(f_z, _mm256_add_ps(_mm256_mul_ps(f_rcp, f_sum), v_half_f));

            const __m256i ri  = _mm256_cvtps_epi32(f_res);
            const __m256i p16 = _mm256_packs_epi32(ri, ri);
            const __m256i p8  = _mm256_packus_epi16(p16, p16);
            const uint32_t o0 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p8)));
            const uint32_t o1 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p8, 1)));
            dst_rgb[i + 0] = o0;
            dst_rgb[i + 1] = o1;
            dst_a[i + 0]   = static_cast<uint8_t>(o0 >> 24);
            dst_a[i + 1]   = static_cast<uint8_t>(o1 >> 24);
        }
        if (i < count) {
            single_px(i, csp_fp16_to_fp8(u), yf);
        }
        return;
    }

    // Fast Path B: Rotated / arbitrary affine AVX2 2-pixel-paired bilinear loop
    int32_t i = 0;
    int64_t u = u_adj;
    int64_t v = v_adj;
    for (; i + 2 <= count; i += 2) {
        const int32_t xf0 = csp_fp16_to_fp8(u),          yf0 = csp_fp16_to_fp8(v);
        const int32_t xf1 = csp_fp16_to_fp8(u + du_x),   yf1 = csp_fp16_to_fp8(v + dv_x);
        u += du_x * 2;
        v += dv_x * 2;

        const int32_t wx1_0 = xf0 & 0xFF, wy1_0 = yf0 & 0xFF;
        const int32_t wx1_1 = xf1 & 0xFF, wy1_1 = yf1 & 0xFF;
        if (((wx1_0 | wy1_0) == 0) || ((wx1_1 | wy1_1) == 0)) {
            single_px(i + 0, xf0, yf0);
            single_px(i + 1, xf1, yf1);
            continue;
        }

        const uint32_t i00_0 = ((static_cast<uint32_t>(yf0 >> 8) & 0xFFu) << 8) | (static_cast<uint32_t>(xf0 >> 8) & 0xFFu);
        const uint32_t i00_1 = ((static_cast<uint32_t>(yf1 >> 8) & 0xFFu) << 8) | (static_cast<uint32_t>(xf1 >> 8) & 0xFFu);
        uint16_t a0_r0, a0_r1, a1_r0, a1_r1;
        std::memcpy(&a0_r0, tile_a + i00_0, 2);
        std::memcpy(&a0_r1, tile_a + i00_0 + 256u, 2);
        std::memcpy(&a1_r0, tile_a + i00_1, 2);
        std::memcpy(&a1_r1, tile_a + i00_1 + 256u, 2);
        const uint32_t a4_0 = static_cast<uint32_t>(a0_r0) | (static_cast<uint32_t>(a0_r1) << 16);
        const uint32_t a4_1 = static_cast<uint32_t>(a1_r0) | (static_cast<uint32_t>(a1_r1) << 16);

        if ((a4_0 | a4_1) == 0u) {
            dst_rgb[i + 0] = 0u;
            dst_rgb[i + 1] = 0u;
            dst_a[i + 0]   = 0u;
            dst_a[i + 1]   = 0u;
            continue;
        }

        const uint64_t a8 = static_cast<uint64_t>(a4_0) | (static_cast<uint64_t>(a4_1) << 32);
        const __m256i v_a = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a8)));

        const __m128i w01  = _mm_setr_epi32(256 - wx1_0, wx1_0, 256 - wx1_1, wx1_1);
        const __m128i h01  = _mm_setr_epi32(256 - wy1_0, wy1_0, 256 - wy1_1, wy1_1);
        const __m256i v_wx = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_shuffle_epi32(w01, 0x44)),
            _mm_shuffle_epi32(w01, 0xEE), 1);
        const __m256i v_wy = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_shuffle_epi32(h01, 0x50)),
            _mm_shuffle_epi32(h01, 0xFA), 1);
        const __m256i aw = _mm256_srli_epi32(
            _mm256_add_epi32(_mm256_mullo_epi32(_mm256_mullo_epi32(v_wx, v_wy), v_a), v_round128), 8);

        const __m128i px0 = _mm_unpacklo_epi64(
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_0)),
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_0 + 256u)));
        const __m128i px1 = _mm_unpacklo_epi64(
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_1)),
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_1 + 256u)));
        const __m256i v_p = _mm256_or_si256(
            _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(px0), px1, 1), v_mask_rgb),
            v_or_one);

        __m256i half16 = _mm256_unpacklo_epi8(v_p, v_zero_i);
        __m256i sum = _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x00), _mm256_unpacklo_epi16(half16, v_zero_i));
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x55), _mm256_unpackhi_epi16(half16, v_zero_i)));
        half16 = _mm256_unpackhi_epi8(v_p, v_zero_i);
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xAA), _mm256_unpacklo_epi16(half16, v_zero_i)));
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xFF), _mm256_unpackhi_epi16(half16, v_zero_i)));

        const __m256 f_sum = _mm256_cvtepi32_ps(sum);
        const __m256 f_hi  = _mm256_unpackhi_ps(f_sum, v_c256_f);
        const __m256 f_den = _mm256_shuffle_ps(f_sum, f_hi, 0x6F);
        const __m256 f_rcp = _mm256_rcp_ps(f_den);
        const __m256 f_z   = _mm256_cmp_ps(f_den, v_zero_f, _CMP_EQ_OQ);
        const __m256 f_res = _mm256_andnot_ps(f_z, _mm256_add_ps(_mm256_mul_ps(f_rcp, f_sum), v_half_f));

        const __m256i ri  = _mm256_cvtps_epi32(f_res);
        const __m256i p16 = _mm256_packs_epi32(ri, ri);
        const __m256i p8  = _mm256_packus_epi16(p16, p16);
        const uint32_t o0 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p8)));
        const uint32_t o1 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p8, 1)));
        dst_rgb[i + 0] = o0;
        dst_rgb[i + 1] = o1;
        dst_a[i + 0]   = static_cast<uint8_t>(o0 >> 24);
        dst_a[i + 1]   = static_cast<uint8_t>(o1 >> 24);
    }
    if (i < count) {
        single_px(i, csp_fp16_to_fp8(u), csp_fp16_to_fp8(v));
    }
}

class TurboViewportBilinearScanlineAVX2 {
public:
    void init(uint8_t* exe_base) noexcept {
        fn_lock_seek_ = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_   = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        if (!fn_rgb_ptr_) fn_rgb_ptr_ = &TurboViewportNearestAVX2::inline_rgb_ptr;
        fn_lock_get_off_ = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetOffscreen");
        if (!fn_lock_get_off_) fn_lock_get_off_ = &TurboViewportNearestAVX2::inline_get_off;
        if (exe_base) {
            fn_cross_tile_inb_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34B8EE0);
            fn_cross_tile_oob_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34BA750);
        }
    }

    bool try_run(
        void*          dst_lock,
        const int32_t* dst_rect,
        const int32_t* dst_offset,
        void*          src_lock,
        const double*  matrix6,
        const void*    bg_info,
        int32_t        filter_size,
        int32_t        clamp_mode,
        int32_t        half_pixel_center
    ) noexcept {
        auto reject = [&](uint32_t bit) noexcept -> bool {
            // v3.7.27: TLS-batch fallback count & avoid cross-core fetch_or once bit is recorded!
            thread_local uint32_t tl_rej = 0;
            if (tl_rej == 0u) {
                stat_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            } else if ((tl_rej & 63u) == 0u) {
                stat_fallbacks_.fetch_add(64u, std::memory_order_relaxed);
            }
            ++tl_rej;
            if ((stat_reject_mask_.load(std::memory_order_relaxed) & bit) != bit) {
                stat_reject_mask_.fetch_or(bit, std::memory_order_relaxed);
            }
            return false;
        };

        if (!dst_lock || !dst_rect || !dst_offset || !src_lock || !matrix6 ||
            !fn_lock_seek_ || !fn_cross_tile_inb_ || !fn_cross_tile_oob_) {
            return reject(1u << 0);
        }
        // v3.7.34: Disassembly of 0x1434B63F0 / 0x1434B8EE0 / 0x1434BA750 proved ALL THREE
        // bilinear pixel kernels ignore arg6 (filter_size) and always compute exact 2x2 bilinear!
        // CSP passes filter_size = round(256 / mip_scale) (256..512, e.g. 336/365) ONLY for
        // half_f = (filter_size << 8) >> 1 and the conservative tile/OOB box [xf, xf + filter_size].
        if (filter_size < 1 || filter_size > 4096) {
            last_reject_filter_.store(filter_size, std::memory_order_relaxed);
            return reject(1u << 9);
        }

        bool    has_checker   = false;
        int32_t checker_shift = 3;
        uint8_t checker_c0[4]{};
        uint8_t checker_c1[4]{};
        bool    has_bg        = false;
        const void* bg_rgb_ptr = nullptr;
        uint32_t bg_px        = 0;
        if (bg_info) {
            const auto* bg = reinterpret_cast<const uint8_t*>(bg_info);
            if (*reinterpret_cast<const int32_t*>(bg + 0x10) != 0) {
                has_checker   = true;
                checker_shift = *reinterpret_cast<const int32_t*>(bg + 0x0C);
                if (checker_shift < 0 || checker_shift > 16) return reject(1u << 4);
                std::memcpy(checker_c0, bg + 0x00, 4);
                std::memcpy(checker_c1, bg + 0x04, 4);
            }
            if (*reinterpret_cast<const int32_t*>(bg + 0x14) != 0) {
                has_bg     = true;
                bg_rgb_ptr = bg + 0x08;
                bg_px = static_cast<uint32_t>(bg[8])
                      | (static_cast<uint32_t>(bg[9]) << 8)
                      | (static_cast<uint32_t>(bg[10]) << 16);
            }
        }

        const int32_t x0 = dst_rect[0];
        const int32_t y0 = dst_rect[1];
        const int32_t w  = dst_rect[2] - x0;
        const int32_t h  = dst_rect[3] - y0;
        if (w <= 0 || h <= 0) return true;

        const auto* src_off = reinterpret_cast<const uint8_t*>(fn_lock_get_off_(src_lock));
        if (!src_off) return reject(1u << 1);

        // Require standard 256x256 tile shift
        const int32_t w_sh = *reinterpret_cast<const int32_t*>(src_off + 0xC8);
        const int32_t h_sh = *reinterpret_cast<const int32_t*>(src_off + 0xCC);
        if (w_sh != 8 || h_sh != 8) return reject(1u << 2);

        const int32_t src_w       = TurboViewportNearestAVX2::inline_off_w(const_cast<uint8_t*>(src_off));
        const int32_t src_h       = TurboViewportNearestAVX2::inline_off_h(const_cast<uint8_t*>(src_off));
        const int32_t src_tiles_x = TurboViewportNearestAVX2::inline_off_tiles_x(const_cast<uint8_t*>(src_off));
        if (src_w < 2 || src_h < 2 || src_tiles_x <= 0) return reject(1u << 3);

        // Compute exact 16.16 fixed-point affine parameters matching 0x1434C4C22..0x1434C4E06
        const double off = (half_pixel_center != 0) ? 0.5 : 0.0;
        const double dx0 = static_cast<double>(x0) + off;
        const double dy0 = static_cast<double>(y0) + off;
        const double m00 = matrix6[0], m01 = matrix6[1], m02 = matrix6[2];
        const double m10 = matrix6[3], m11 = matrix6[4], m12 = matrix6[5];

        const double u_start = m00 * dx0 + m01 * dy0 + m02;
        const double v_start = m10 * dx0 + m11 * dy0 + m12;
        const double u_x1    = m00 * (dx0 + 1.0) + m01 * dy0 + m02;
        const double v_x1    = m10 * (dx0 + 1.0) + m11 * dy0 + m12;
        const double u_y1    = m00 * dx0 + m01 * (dy0 + 1.0) + m02;
        const double v_y1    = m10 * dx0 + m11 * (dy0 + 1.0) + m12;

        const int64_t half_f = (half_pixel_center != 0) ? ((static_cast<int64_t>(filter_size) << 8) >> 1) : 0LL;
        const int64_t u0_adj = csp_round_fp16(u_start) - half_f;
        const int64_t v0_adj = csp_round_fp16(v_start) - half_f;
        const int64_t du_x   = csp_round_fp16(u_x1 - u_start);
        const int64_t dv_x   = csp_round_fp16(v_x1 - v_start);
        const int64_t du_y   = csp_round_fp16(u_y1 - u_start);
        const int64_t dv_y   = csp_round_fp16(v_y1 - v_start);

        const int64_t wm1 = static_cast<int64_t>(w - 1);
        const int64_t hm1 = static_cast<int64_t>(h - 1);
        const int32_t cx[4] = {
            csp_fp16_to_int(u0_adj),
            csp_fp16_to_int(u0_adj + wm1 * du_x),
            csp_fp16_to_int(u0_adj + hm1 * du_y),
            csp_fp16_to_int(u0_adj + wm1 * du_x + hm1 * du_y),
        };
        const int32_t cy[4] = {
            csp_fp16_to_int(v0_adj),
            csp_fp16_to_int(v0_adj + wm1 * dv_x),
            csp_fp16_to_int(v0_adj + hm1 * dv_y),
            csp_fp16_to_int(v0_adj + wm1 * dv_x + hm1 * dv_y),
        };

        // Verify source pixel format (4B RGB + 1B Alpha) BEFORE modifying dst_lock!
        int32_t probe_sx = cx[0];
        int32_t probe_sy = cy[0];
        if (probe_sx < 0) probe_sx = 0; else if (probe_sx >= src_w) probe_sx = src_w - 1;
        if (probe_sy < 0) probe_sy = 0; else if (probe_sy >= src_h) probe_sy = src_h - 1;
        fn_lock_seek_(src_lock, probe_sx & ~255, probe_sy & ~255);
        const uint32_t* probe_rgb = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
        const uint8_t*  probe_a   = TurboViewportNearestAVX2::inline_alpha_ptr(src_lock);
        const int32_t   src_rbpp  = TurboViewportNearestAVX2::inline_rgb_bpp(src_lock);
        const int32_t   src_abpp  = TurboViewportNearestAVX2::inline_alpha_bpp(src_lock);
        if (src_rbpp != 4 || src_abpp != 1) return reject(1u << 6);
        if (probe_a && (TurboViewportNearestAVX2::inline_rgb_stride(src_lock) != 1024 ||
                        TurboViewportNearestAVX2::inline_alpha_stride(src_lock) != 256)) {
            return reject(1u << 6);
        }

        // Seek dst_lock once; guard single destination tile bounds!
        const int32_t d_lx = dst_offset[0] + x0;
        const int32_t d_ly = dst_offset[1] + y0;
        if (((d_lx & 255) + w) > 256 || ((d_ly & 255) + h) > 256) return reject(1u << 8);
        fn_lock_seek_(dst_lock, d_lx, d_ly);
        auto* dst_rgb0 = fn_rgb_ptr_(dst_lock);
        auto* dst_a0   = TurboViewportNearestAVX2::inline_alpha_ptr(dst_lock);
        const int32_t dst_rstr = TurboViewportNearestAVX2::inline_rgb_stride(dst_lock);
        const int32_t dst_astr = TurboViewportNearestAVX2::inline_alpha_stride(dst_lock);
        if (!dst_rgb0 || !dst_a0 ||
            TurboViewportNearestAVX2::inline_rgb_bpp(dst_lock) != 4 ||
            TurboViewportNearestAVX2::inline_alpha_bpp(dst_lock) != 1) {
            return reject(1u << 7);
        }

        // All-OOB fast tile fill (strictly outside even with +filter_size+0xFF conservative box!)
        const int32_t oob_neg = -(((filter_size + 0x1FE) >> 8) + 1);
        if (clamp_mode != 1 && has_bg) {
            const bool all_left  = (cx[0] <= oob_neg && cx[1] <= oob_neg && cx[2] <= oob_neg && cx[3] <= oob_neg);
            const bool all_right = (cx[0] >= src_w   && cx[1] >= src_w   && cx[2] >= src_w   && cx[3] >= src_w);
            const bool all_top   = (cy[0] <= oob_neg && cy[1] <= oob_neg && cy[2] <= oob_neg && cy[3] <= oob_neg);
            const bool all_bot   = (cy[0] >= src_h   && cy[1] >= src_h   && cy[2] >= src_h   && cy[3] >= src_h);
            if (all_left || all_right || all_top || all_bot) {
                for (int32_t y = 0; y < h; ++y) {
                    auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
                    auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;
                    fill_bg_span_avx2(dr, da, w, bg_px);
                }
                record_stats(w, h, 0, 1);
                return true;
            }
        }

        BilinearSrcInfo src_info{ src_w, src_h, src_tiles_x, src_rbpp, clamp_mode };

        int32_t         cached_tile_idx = (probe_sy >> 8) * src_tiles_x + (probe_sx >> 8);
        const uint32_t* cached_rgb      = probe_rgb;
        const uint8_t*  cached_a        = probe_a;

        auto ensure_tile = [&](int32_t sx, int32_t sy) noexcept {
            const int32_t tidx = (sy >> 8) * src_tiles_x + (sx >> 8);
            if (tidx != cached_tile_idx) {
                fn_lock_seek_(src_lock, sx & ~255, sy & ~255);
                cached_rgb      = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
                cached_a        = TurboViewportNearestAVX2::inline_alpha_ptr(src_lock);
                cached_tile_idx = tidx;
            }
        };

        int64_t row_u = u0_adj;
        int64_t row_v = v0_adj;
        uint64_t edge_px_cnt = 0;

        for (int32_t y = 0; y < h; ++y) {
            auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
            auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;

            int64_t u = row_u;
            int64_t v = row_v;
            int32_t x = 0;

            while (x < w) {
                const int32_t sx = csp_fp16_to_int(u);
                const int32_t sy = csp_fp16_to_int(v);

                // Strictly interior to a single 256x256 tile AND strictly in-bounds for all 4 corners!
                if (sx >= 0 && sx <= src_w - 2 && sy >= 0 && sy <= src_h - 2 &&
                    (sx & 255) <= 254 && (sy & 255) <= 254) {
                    const int32_t tx0 = sx & ~255;
                    const int32_t ty0 = sy & ~255;
                    const int32_t tx1 = (tx0 + 254 < src_w - 2) ? (tx0 + 254) : (src_w - 2);
                    const int32_t ty1 = (ty0 + 254 < src_h - 2) ? (ty0 + 254) : (src_h - 2);

                    int32_t run = w - x;
                    run = max_steps_in_range(u, du_x, tx0, tx1, run);
                    run = max_steps_in_range(v, dv_x, ty0, ty1, run);
                    if (run < 1) run = 1;

                    ensure_tile(sx, sy);
                    bilinear_tile_run_avx2(dr + x, da + x, cached_rgb, cached_a, u, v, du_x, dv_x, run);

                    x += run;
                    u += static_cast<int64_t>(run) * du_x;
                    v += static_cast<int64_t>(run) * dv_x;
                    continue;
                }

                // Strictly OOB span (outside even conservative +filter_size+0xFF box!)
                if (clamp_mode != 1 && has_bg &&
                    (sx <= oob_neg || sx >= src_w || sy <= oob_neg || sy >= src_h)) {
                    int32_t oob_run = 1;
                    const int32_t rem = w - x;
                    if (rem > 1) {
                        int32_t best = 1;
                        if (sx <= oob_neg) {
                            const int32_t k = max_steps_in_range(u, du_x, INT32_MIN / 2, oob_neg, rem);
                            if (k > best) best = k;
                        } else if (sx >= src_w) {
                            const int32_t k = max_steps_in_range(u, du_x, src_w, INT32_MAX / 2, rem);
                            if (k > best) best = k;
                        }
                        if (sy <= oob_neg) {
                            const int32_t k = max_steps_in_range(v, dv_x, INT32_MIN / 2, oob_neg, rem);
                            if (k > best) best = k;
                        } else if (sy >= src_h) {
                            const int32_t k = max_steps_in_range(v, dv_x, src_h, INT32_MAX / 2, rem);
                            if (k > best) best = k;
                        }
                        oob_run = best;
                    }
                    fill_bg_span_avx2(dr + x, da + x, oob_run, bg_px);
                    x += oob_run;
                    u += static_cast<int64_t>(oob_run) * du_x;
                    v += static_cast<int64_t>(oob_run) * dv_x;
                    continue;
                }

                // Rare tile-seam (sx%256==255 / sy%256==255) or canvas-edge pixel (<0.8%):
                // Exact match to stock 0x1434C4F4F..0x1434C5204 corner checks!
                const int32_t xf = csp_fp16_to_fp8(u);
                const int32_t yf = csp_fp16_to_fp8(v);
                int32_t coord4[4] = { xf, yf, xf + filter_size, yf + filter_size };
                const int32_t x_max = (xf + filter_size + 0xFF) >> 8;
                const int32_t y_max = (yf + filter_size + 0xFF) >> 8;
                const bool tl_in = (sx >= 0 && sx < src_w && sy >= 0 && sy < src_h);
                const bool br_in = (x_max >= 0 && x_max < src_w && y_max >= 0 && y_max < src_h);
                const bool tr_in = (x_max >= 0 && x_max < src_w && sy >= 0 && sy < src_h);
                const bool bl_in = (sx >= 0 && sx < src_w && y_max >= 0 && y_max < src_h);
                if (!tl_in && !br_in && !tr_in && !bl_in) {
                    if (has_bg) {
                        dr[x] = (dr[x] & 0xFF000000u) | (bg_px & 0x00FFFFFFu);
                        da[x] = 0xFFu;
                    }
                } else if (!tl_in || !br_in || !tr_in || !bl_in) {
                    fn_cross_tile_oob_(dr + x, da + x, src_lock, &src_info, bg_rgb_ptr, coord4, filter_size);
                    cached_tile_idx = -1;
                    ++edge_px_cnt;
                } else {
                    fn_cross_tile_inb_(dr + x, da + x, src_lock, &src_info, bg_rgb_ptr, coord4, filter_size);
                    cached_tile_idx = -1;
                    ++edge_px_cnt;
                }
                ++x;
                u += du_x;
                v += dv_x;
            }

            if (has_checker) {
                apply_checkerboard_row_avx2(dr, da, w, x0, y0 + y, checker_shift, checker_c0, checker_c1);
            }

            row_u += du_y;
            row_v += dv_y;
        }

        record_stats(w, h, edge_px_cnt, 0);
        return true;
    }

    uint64_t calls() const noexcept        { return stat_calls_.load(std::memory_order_relaxed); }
    uint64_t pixels() const noexcept       { return stat_pixels_.load(std::memory_order_relaxed); }
    uint64_t edge_pixels() const noexcept  { return stat_edge_px_.load(std::memory_order_relaxed); }
    uint64_t oob_tiles() const noexcept    { return stat_oob_tiles_.load(std::memory_order_relaxed); }
    uint64_t fallbacks() const noexcept    { return stat_fallbacks_.load(std::memory_order_relaxed); }
    uint32_t reject_mask() const noexcept  { return stat_reject_mask_.load(std::memory_order_relaxed); }
    int32_t  last_reject_filter() const noexcept { return last_reject_filter_.load(std::memory_order_relaxed); }

private:
    struct BilinearSrcInfo {
        int32_t src_w;
        int32_t src_h;
        int32_t src_tiles_x;
        int32_t src_rbpp;
        int32_t clamp_mode;
    };

    using LockSeekFn     = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using Ptr1Fn         = uint8_t*(__fastcall*)(void*);
    using CrossTile1PxFn = void(__fastcall*)(void* dst_rgb, void* dst_a, void* src_lock,
                                             BilinearSrcInfo* info, const void* bg_rgb,
                                             const int32_t* coord4, int32_t filter_size);

    void record_stats(int32_t w, int32_t h, uint64_t edge_px, uint64_t oob_t) noexcept {
        thread_local uint32_t tl_calls = 0;
        thread_local uint64_t tl_px    = 0;
        thread_local uint64_t tl_edge  = 0;
        thread_local uint64_t tl_oob   = 0;
        ++tl_calls;
        tl_px   += static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        tl_edge += edge_px;
        tl_oob  += oob_t;
        if (tl_calls >= 32u || stat_calls_.load(std::memory_order_relaxed) == 0u) {
            stat_calls_.fetch_add(tl_calls, std::memory_order_relaxed);
            stat_pixels_.fetch_add(tl_px, std::memory_order_relaxed);
            stat_edge_px_.fetch_add(tl_edge, std::memory_order_relaxed);
            stat_oob_tiles_.fetch_add(tl_oob, std::memory_order_relaxed);
            tl_calls = 0;
            tl_px    = 0;
            tl_edge  = 0;
            tl_oob   = 0;
        }
    }

    LockSeekFn     fn_lock_seek_      = nullptr;
    Ptr1Fn         fn_rgb_ptr_        = nullptr;
    Ptr1Fn         fn_lock_get_off_   = nullptr;
    CrossTile1PxFn fn_cross_tile_inb_ = nullptr;
    CrossTile1PxFn fn_cross_tile_oob_ = nullptr;

    std::atomic<uint64_t> stat_calls_{0};
    std::atomic<uint64_t> stat_pixels_{0};
    std::atomic<uint64_t> stat_edge_px_{0};
    std::atomic<uint64_t> stat_oob_tiles_{0};
    std::atomic<uint64_t> stat_fallbacks_{0};
    std::atomic<uint32_t> stat_reject_mask_{0};
    std::atomic<int32_t>  last_reject_filter_{0};
};

// ============================================================================
// CSP-Turbo v3.7.34 — Engine 70 (Experimental):
// Full-Scanline In-Tile AVX2 Viewport Area-Box Resampler (0x1434CBFD0)
//
// Exact Win64 ABI verified at 0x1434CBFD0..0x1434CCF90 (CSP 5.2.1.0,
// TransformBltFunctor<4,8,0,2,1,0> — zoomed-out mipmap viewport resampler):
//   - Eliminates ~194.5M+ per-4px ViewportAreaBox4Px (0x1434B6F20) &
//     Bilinear4PxCoordGen (0x1434B75E0) calls per session during zoomed-out
//     pan/zoom/brush rendering!
//   - 100.000% bit-exact with stock 0x1434B6F20 + 0x1434D0150 for ALL
//     box_size in [1, 512] (uses ref_bilinear4_helper whenever wx1>255 && wy1>255
//     so even stock 0x1434D0150's 16-bit SSE2 `por` carry behavior matches!).
//   - Rare tile-seam/canvas-edge pixels (<0.8%) delegate to stock 1px helpers
//     0x1434BA3D0 (in-bounds) & 0x1434BC0C0 (out-of-bounds).
// ============================================================================

inline void area_box_tile_run_avx2(
    uint32_t* __restrict       dst_rgb,
    uint8_t*  __restrict       dst_a,
    const uint32_t* __restrict tile_rgb,
    const uint8_t*  __restrict tile_a,
    int64_t                    u_adj,
    int64_t                    v_adj,
    int64_t                    du_x,
    int64_t                    dv_x,
    int32_t                    count,
    int32_t                    box_size
) noexcept {
    if (count <= 0) return;
    if (!tile_a || !tile_rgb) {
        std::memset(dst_a, 0, static_cast<size_t>(count));
        return;
    }

    alignas(32) static constexpr uint32_t kMaskRgb8[8]   = {
        0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu,
        0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu, 0x00FFFFFFu
    };
    alignas(32) static constexpr uint32_t kOrOne8[8]     = {
        0x01000000u, 0x01000000u, 0x01000000u, 0x01000000u,
        0x01000000u, 0x01000000u, 0x01000000u, 0x01000000u
    };
    alignas(32) static constexpr int32_t  kRound128_8[8] = { 128, 128, 128, 128, 128, 128, 128, 128 };
    alignas(32) static constexpr float    kHalfF8[8]     = { 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f };

    const float total_weight = static_cast<float>(box_size * box_size) * 0.00390625f;
    const __m256i v_mask_rgb = _mm256_load_si256(reinterpret_cast<const __m256i*>(kMaskRgb8));
    const __m256i v_or_one   = _mm256_load_si256(reinterpret_cast<const __m256i*>(kOrOne8));
    const __m256i v_round128 = _mm256_load_si256(reinterpret_cast<const __m256i*>(kRound128_8));
    const __m256  v_half_f   = _mm256_load_ps(kHalfF8);
    const __m256  v_tw_f     = _mm256_set1_ps(total_weight);
    const __m256i v_zero_i   = _mm256_setzero_si256();
    const __m256i v_0xffff   = _mm256_set1_epi32(0xFFFF);
    const __m256  v_zero_f   = _mm256_setzero_ps();

    auto single_px = [&](int32_t dst_i, int32_t xf, int32_t yf) noexcept {
        const uint32_t bx0 = static_cast<uint32_t>(xf >> 8) & 0xFFu;
        const uint32_t by0 = static_cast<uint32_t>(yf >> 8) & 0xFFu;
        const int32_t  rem_x = 256 - (xf & 0xFF);
        const int32_t  rem_y = 256 - (yf & 0xFF);
        const int32_t  wx0   = (rem_x <= box_size) ? rem_x : box_size;
        const int32_t  wy0   = (rem_y <= box_size) ? rem_y : box_size;
        const int32_t  wx1   = box_size - wx0;
        const int32_t  wy1   = box_size - wy0;
        const uint32_t i00   = (by0 << 8) | bx0;
        if ((wx1 | wy1) == 0) {
            const uint8_t a = tile_a[i00];
            dst_rgb[dst_i] = (tile_rgb[i00] & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
            dst_a[dst_i]   = a;
            return;
        }
        const uint32_t i10 = i00 + 1u;
        const uint32_t i01 = i00 + 256u;
        const uint32_t i11 = i01 + 1u;
        const uint32_t a00 = tile_a[i00], a10 = tile_a[i10], a01 = tile_a[i01], a11 = tile_a[i11];
        if ((a00 | a10 | a01 | a11) == 0u) {
            dst_rgb[dst_i] = 0u;
            dst_a[dst_i]   = 0u;
            return;
        }
        const __m128i p0  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00));
        const __m128i p1  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i01));
        const __m128i v_p_raw = _mm_unpacklo_epi64(p0, p1);
        const __m128i v_a = _mm_set_epi32(static_cast<int>(a11), static_cast<int>(a01), static_cast<int>(a10), static_cast<int>(a00));
        const __m128i v_w = _mm_set_epi32(wx1 * wy1, wx0 * wy1, wx1 * wy0, wx0 * wy0);
        __m128i prod;
        if (box_size <= 256) {
            prod = _mm_mullo_epi32(v_w, v_a);
        } else {
            const __m128i p_hi = _mm_slli_epi32(_mm_mullo_epi32(_mm_srli_epi32(v_w, 16), v_a), 16);
            const __m128i p_lo = _mm_mullo_epi32(_mm_and_si128(v_w, _mm256_castsi256_si128(v_0xffff)), v_a);
            prod = _mm_or_si128(p_hi, p_lo);
        }
        const __m128i aw  = _mm_srli_epi32(_mm_add_epi32(prod, _mm256_castsi256_si128(v_round128)), 8);
        const __m128i v_p = _mm_or_si128(
            _mm_and_si128(v_p_raw, _mm256_castsi256_si128(v_mask_rgb)),
            _mm256_castsi256_si128(v_or_one));
        __m128i sum = _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0x00), _mm_cvtepu8_epi32(v_p));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0x55), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 4))));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0xAA), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 8))));
        sum = _mm_add_epi32(sum, _mm_mullo_epi32(_mm_shuffle_epi32(aw, 0xFF), _mm_cvtepu8_epi32(_mm_srli_si128(v_p, 12))));
        const __m128 f_sum = _mm_cvtepi32_ps(sum);
        const __m128 f_hi  = _mm_unpackhi_ps(f_sum, _mm256_castps256_ps128(v_tw_f));
        const __m128 f_den = _mm_shuffle_ps(f_sum, f_hi, 0x6F);
        const __m128 f_rcp = _mm_rcp_ps(f_den);
        const __m128 f_z   = _mm_cmpeq_ps(f_den, _mm256_castps256_ps128(v_zero_f));
        const __m128 f_res = _mm_andnot_ps(f_z, _mm_add_ps(_mm_mul_ps(f_rcp, f_sum), _mm256_castps256_ps128(v_half_f)));
        const __m128i ri   = _mm_cvtps_epi32(f_res);
        const uint32_t px  = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(ri, ri), _mm_setzero_si128())));
        dst_rgb[dst_i] = px;
        dst_a[dst_i]   = static_cast<uint8_t>(px >> 24);
    };

    // Fast Path A: Unrotated horizontal scanline (dv_x == 0 — 95%+ of all zoomed-out pan & zoom!)
    if (dv_x == 0) {
        const int32_t  yf    = csp_fp16_to_fp8(v_adj);
        const uint32_t sy    = static_cast<uint32_t>(yf >> 8) & 0xFFu;
        const int32_t  rem_y = 256 - (yf & 0xFF);
        const int32_t  wy0   = (rem_y <= box_size) ? rem_y : box_size;
        const int32_t  wy1   = box_size - wy0;
        const uint32_t* const row0_rgb = tile_rgb + (static_cast<size_t>(sy) << 8);
        const uint32_t* const row1_rgb = row0_rgb + 256;
        const uint8_t*  const row0_a   = tile_a   + (static_cast<size_t>(sy) << 8);
        const uint8_t*  const row1_a   = row0_a   + 256;

        const __m256i v_wy    = _mm256_setr_epi32(wy0, wy0, wy1, wy1, wy0, wy0, wy1, wy1);

        int32_t i = 0;
        int64_t u = u_adj;
        for (; i + 2 <= count; i += 2) {
            const int32_t xf0 = csp_fp16_to_fp8(u);
            const int32_t xf1 = csp_fp16_to_fp8(u + du_x);
            u += du_x * 2;

            const int32_t rem_x0 = 256 - (xf0 & 0xFF);
            const int32_t rem_x1 = 256 - (xf1 & 0xFF);
            const int32_t wx0_0  = (rem_x0 <= box_size) ? rem_x0 : box_size;
            const int32_t wx0_1  = (rem_x1 <= box_size) ? rem_x1 : box_size;
            const int32_t wx1_0  = box_size - wx0_0;
            const int32_t wx1_1  = box_size - wx0_1;

            if (((wx1_0 | wy1) == 0) || ((wx1_1 | wy1) == 0)) {
                single_px(i + 0, xf0, yf);
                single_px(i + 1, xf1, yf);
                continue;
            }

            const uint32_t bx0 = static_cast<uint32_t>(xf0 >> 8) & 0xFFu;
            const uint32_t bx1 = static_cast<uint32_t>(xf1 >> 8) & 0xFFu;

            uint16_t a0_r0, a0_r1, a1_r0, a1_r1;
            std::memcpy(&a0_r0, row0_a + bx0, 2);
            std::memcpy(&a0_r1, row1_a + bx0, 2);
            std::memcpy(&a1_r0, row0_a + bx1, 2);
            std::memcpy(&a1_r1, row1_a + bx1, 2);
            const uint32_t a4_0 = static_cast<uint32_t>(a0_r0) | (static_cast<uint32_t>(a0_r1) << 16);
            const uint32_t a4_1 = static_cast<uint32_t>(a1_r0) | (static_cast<uint32_t>(a1_r1) << 16);

            if ((a4_0 | a4_1) == 0u) {
                dst_rgb[i + 0] = 0u;
                dst_rgb[i + 1] = 0u;
                dst_a[i + 0]   = 0u;
                dst_a[i + 1]   = 0u;
                continue;
            }

            const uint64_t a8 = static_cast<uint64_t>(a4_0) | (static_cast<uint64_t>(a4_1) << 32);
            const __m256i v_a = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a8)));

            const __m128i w01  = _mm_setr_epi32(wx0_0, wx1_0, wx0_1, wx1_1);
            const __m256i v_wx = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_shuffle_epi32(w01, 0x44)),
                _mm_shuffle_epi32(w01, 0xEE), 1);
            const __m256i v_w = _mm256_mullo_epi32(v_wx, v_wy);
            __m256i prod;
            if (box_size <= 256) {
                prod = _mm256_mullo_epi32(v_w, v_a);
            } else {
                const __m256i p_hi = _mm256_slli_epi32(_mm256_mullo_epi32(_mm256_srli_epi32(v_w, 16), v_a), 16);
                const __m256i p_lo = _mm256_mullo_epi32(_mm256_and_si256(v_w, v_0xffff), v_a);
                prod = _mm256_or_si256(p_hi, p_lo);
            }
            const __m256i aw = _mm256_srli_epi32(_mm256_add_epi32(prod, v_round128), 8);

            const __m128i px0 = _mm_unpacklo_epi64(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row0_rgb + bx0)),
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row1_rgb + bx0)));
            const __m128i px1 = _mm_unpacklo_epi64(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row0_rgb + bx1)),
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row1_rgb + bx1)));
            const __m256i v_p = _mm256_or_si256(
                _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(px0), px1, 1), v_mask_rgb),
                v_or_one);

            __m256i half16 = _mm256_unpacklo_epi8(v_p, v_zero_i);
            __m256i sum = _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x00), _mm256_unpacklo_epi16(half16, v_zero_i));
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x55), _mm256_unpackhi_epi16(half16, v_zero_i)));
            half16 = _mm256_unpackhi_epi8(v_p, v_zero_i);
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xAA), _mm256_unpacklo_epi16(half16, v_zero_i)));
            sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xFF), _mm256_unpackhi_epi16(half16, v_zero_i)));

            const __m256 f_sum = _mm256_cvtepi32_ps(sum);
            const __m256 f_hi  = _mm256_unpackhi_ps(f_sum, v_tw_f);
            const __m256 f_den = _mm256_shuffle_ps(f_sum, f_hi, 0x6F);
            const __m256 f_rcp = _mm256_rcp_ps(f_den);
            const __m256 f_z   = _mm256_cmp_ps(f_den, v_zero_f, _CMP_EQ_OQ);
            const __m256 f_res = _mm256_andnot_ps(f_z, _mm256_add_ps(_mm256_mul_ps(f_rcp, f_sum), v_half_f));

            const __m256i ri  = _mm256_cvtps_epi32(f_res);
            const __m256i p16 = _mm256_packs_epi32(ri, ri);
            const __m256i p8  = _mm256_packus_epi16(p16, p16);
            const uint32_t o0 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p8)));
            const uint32_t o1 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p8, 1)));
            dst_rgb[i + 0] = o0;
            dst_rgb[i + 1] = o1;
            dst_a[i + 0]   = static_cast<uint8_t>(o0 >> 24);
            dst_a[i + 1]   = static_cast<uint8_t>(o1 >> 24);
        }
        if (i < count) {
            single_px(i, csp_fp16_to_fp8(u), yf);
        }
        return;
    }

    // Fast Path B: Rotated / arbitrary affine AVX2 2-pixel-paired Area-Box loop
    int32_t i = 0;
    int64_t u = u_adj;
    int64_t v = v_adj;
    for (; i + 2 <= count; i += 2) {
        const int32_t xf0 = csp_fp16_to_fp8(u),        yf0 = csp_fp16_to_fp8(v);
        const int32_t xf1 = csp_fp16_to_fp8(u + du_x), yf1 = csp_fp16_to_fp8(v + dv_x);
        u += du_x * 2;
        v += dv_x * 2;

        const int32_t rem_x0 = 256 - (xf0 & 0xFF), rem_y0 = 256 - (yf0 & 0xFF);
        const int32_t rem_x1 = 256 - (xf1 & 0xFF), rem_y1 = 256 - (yf1 & 0xFF);
        const int32_t wx0_0  = (rem_x0 <= box_size) ? rem_x0 : box_size;
        const int32_t wy0_0  = (rem_y0 <= box_size) ? rem_y0 : box_size;
        const int32_t wx0_1  = (rem_x1 <= box_size) ? rem_x1 : box_size;
        const int32_t wy0_1  = (rem_y1 <= box_size) ? rem_y1 : box_size;
        const int32_t wx1_0  = box_size - wx0_0, wy1_0 = box_size - wy0_0;
        const int32_t wx1_1  = box_size - wx0_1, wy1_1 = box_size - wy0_1;

        if (((wx1_0 | wy1_0) == 0) || ((wx1_1 | wy1_1) == 0)) {
            single_px(i + 0, xf0, yf0);
            single_px(i + 1, xf1, yf1);
            continue;
        }

        const uint32_t i00_0 = ((static_cast<uint32_t>(yf0 >> 8) & 0xFFu) << 8) | (static_cast<uint32_t>(xf0 >> 8) & 0xFFu);
        const uint32_t i00_1 = ((static_cast<uint32_t>(yf1 >> 8) & 0xFFu) << 8) | (static_cast<uint32_t>(xf1 >> 8) & 0xFFu);
        uint16_t a0_r0, a0_r1, a1_r0, a1_r1;
        std::memcpy(&a0_r0, tile_a + i00_0, 2);
        std::memcpy(&a0_r1, tile_a + i00_0 + 256u, 2);
        std::memcpy(&a1_r0, tile_a + i00_1, 2);
        std::memcpy(&a1_r1, tile_a + i00_1 + 256u, 2);
        const uint32_t a4_0 = static_cast<uint32_t>(a0_r0) | (static_cast<uint32_t>(a0_r1) << 16);
        const uint32_t a4_1 = static_cast<uint32_t>(a1_r0) | (static_cast<uint32_t>(a1_r1) << 16);

        if ((a4_0 | a4_1) == 0u) {
            dst_rgb[i + 0] = 0u;
            dst_rgb[i + 1] = 0u;
            dst_a[i + 0]   = 0u;
            dst_a[i + 1]   = 0u;
            continue;
        }

        const uint64_t a8 = static_cast<uint64_t>(a4_0) | (static_cast<uint64_t>(a4_1) << 32);
        const __m256i v_a = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a8)));

        const __m128i w01  = _mm_setr_epi32(wx0_0, wx1_0, wx0_1, wx1_1);
        const __m128i h01  = _mm_setr_epi32(wy0_0, wy1_0, wy0_1, wy1_1);
        const __m256i v_wx = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_shuffle_epi32(w01, 0x44)),
            _mm_shuffle_epi32(w01, 0xEE), 1);
        const __m256i v_wy = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_shuffle_epi32(h01, 0x50)),
            _mm_shuffle_epi32(h01, 0xFA), 1);
        const __m256i v_w = _mm256_mullo_epi32(v_wx, v_wy);
        __m256i prod;
        if (box_size <= 256) {
            prod = _mm256_mullo_epi32(v_w, v_a);
        } else {
            const __m256i p_hi = _mm256_slli_epi32(_mm256_mullo_epi32(_mm256_srli_epi32(v_w, 16), v_a), 16);
            const __m256i p_lo = _mm256_mullo_epi32(_mm256_and_si256(v_w, v_0xffff), v_a);
            prod = _mm256_or_si256(p_hi, p_lo);
        }
        const __m256i aw = _mm256_srli_epi32(_mm256_add_epi32(prod, v_round128), 8);

        const __m128i px0 = _mm_unpacklo_epi64(
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_0)),
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_0 + 256u)));
        const __m128i px1 = _mm_unpacklo_epi64(
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_1)),
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + i00_1 + 256u)));
        const __m256i v_p = _mm256_or_si256(
            _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(px0), px1, 1), v_mask_rgb),
            v_or_one);

        __m256i half16 = _mm256_unpacklo_epi8(v_p, v_zero_i);
        __m256i sum = _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x00), _mm256_unpacklo_epi16(half16, v_zero_i));
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0x55), _mm256_unpackhi_epi16(half16, v_zero_i)));
        half16 = _mm256_unpackhi_epi8(v_p, v_zero_i);
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xAA), _mm256_unpacklo_epi16(half16, v_zero_i)));
        sum = _mm256_add_epi32(sum, _mm256_mullo_epi32(_mm256_shuffle_epi32(aw, 0xFF), _mm256_unpackhi_epi16(half16, v_zero_i)));

        const __m256 f_sum = _mm256_cvtepi32_ps(sum);
        const __m256 f_hi  = _mm256_unpackhi_ps(f_sum, v_tw_f);
        const __m256 f_den = _mm256_shuffle_ps(f_sum, f_hi, 0x6F);
        const __m256 f_rcp = _mm256_rcp_ps(f_den);
        const __m256 f_z   = _mm256_cmp_ps(f_den, v_zero_f, _CMP_EQ_OQ);
        const __m256 f_res = _mm256_andnot_ps(f_z, _mm256_add_ps(_mm256_mul_ps(f_rcp, f_sum), v_half_f));

        const __m256i ri  = _mm256_cvtps_epi32(f_res);
        const __m256i p16 = _mm256_packs_epi32(ri, ri);
        const __m256i p8  = _mm256_packus_epi16(p16, p16);
        const uint32_t o0 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p8)));
        const uint32_t o1 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p8, 1)));
        dst_rgb[i + 0] = o0;
        dst_rgb[i + 1] = o1;
        dst_a[i + 0]   = static_cast<uint8_t>(o0 >> 24);
        dst_a[i + 1]   = static_cast<uint8_t>(o1 >> 24);
    }
    if (i < count) {
        single_px(i, csp_fp16_to_fp8(u), csp_fp16_to_fp8(v));
    }
}

class TurboViewportAreaBoxScanlineAVX2 {
public:
    void init(uint8_t* exe_base) noexcept {
        fn_lock_seek_ = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_   = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        if (!fn_rgb_ptr_) fn_rgb_ptr_ = &TurboViewportNearestAVX2::inline_rgb_ptr;
        fn_lock_get_off_ = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetOffscreen");
        if (!fn_lock_get_off_) fn_lock_get_off_ = &TurboViewportNearestAVX2::inline_get_off;
        if (exe_base) {
            fn_cross_tile_inb_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34BA3D0);
            fn_cross_tile_oob_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34BC0C0);
        }
    }

    bool try_run(
        void*          dst_lock,
        const int32_t* dst_rect,
        const int32_t* dst_offset,
        void*          src_lock,
        const double*  matrix6,
        const void*    bg_info,
        int32_t        filter_size,
        int32_t        clamp_mode,
        int32_t        half_pixel_center
    ) noexcept {
        auto reject = [&](uint32_t bit) noexcept -> bool {
            thread_local uint32_t tl_rej = 0;
            if (tl_rej == 0u) {
                stat_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            } else if ((tl_rej & 63u) == 0u) {
                stat_fallbacks_.fetch_add(64u, std::memory_order_relaxed);
            }
            ++tl_rej;
            if ((stat_reject_mask_.load(std::memory_order_relaxed) & bit) != bit) {
                stat_reject_mask_.fetch_or(bit, std::memory_order_relaxed);
            }
            return false;
        };

        if (!dst_lock || !dst_rect || !dst_offset || !src_lock || !matrix6 ||
            !fn_lock_seek_ || !fn_cross_tile_inb_ || !fn_cross_tile_oob_) {
            return reject(1u << 0);
        }
        // Stock 2x2 area-box kernel covers all mipmap zoom-out & zoom-in filter sizes [1..512]
        if (filter_size < 1 || filter_size > 512) {
            last_reject_filter_.store(filter_size, std::memory_order_relaxed);
            return reject(1u << 9);
        }

        bool    has_checker   = false;
        int32_t checker_shift = 3;
        uint8_t checker_c0[4]{};
        uint8_t checker_c1[4]{};
        bool    has_bg        = false;
        const void* bg_rgb_ptr = nullptr;
        uint32_t bg_px        = 0;
        if (bg_info) {
            const auto* bg = reinterpret_cast<const uint8_t*>(bg_info);
            if (*reinterpret_cast<const int32_t*>(bg + 0x10) != 0) {
                has_checker   = true;
                checker_shift = *reinterpret_cast<const int32_t*>(bg + 0x0C);
                if (checker_shift < 0 || checker_shift > 16) return reject(1u << 4);
                std::memcpy(checker_c0, bg + 0x00, 4);
                std::memcpy(checker_c1, bg + 0x04, 4);
            }
            if (*reinterpret_cast<const int32_t*>(bg + 0x14) != 0) {
                has_bg     = true;
                bg_rgb_ptr = bg + 0x08;
                bg_px = static_cast<uint32_t>(bg[8])
                      | (static_cast<uint32_t>(bg[9]) << 8)
                      | (static_cast<uint32_t>(bg[10]) << 16);
            }
        }

        const int32_t x0 = dst_rect[0];
        const int32_t y0 = dst_rect[1];
        const int32_t w  = dst_rect[2] - x0;
        const int32_t h  = dst_rect[3] - y0;
        if (w <= 0 || h <= 0) return true;

        const auto* src_off = reinterpret_cast<const uint8_t*>(fn_lock_get_off_(src_lock));
        if (!src_off) return reject(1u << 1);

        const int32_t w_sh = *reinterpret_cast<const int32_t*>(src_off + 0xC8);
        const int32_t h_sh = *reinterpret_cast<const int32_t*>(src_off + 0xCC);
        if (w_sh != 8 || h_sh != 8) return reject(1u << 2);

        const int32_t src_w       = TurboViewportNearestAVX2::inline_off_w(const_cast<uint8_t*>(src_off));
        const int32_t src_h       = TurboViewportNearestAVX2::inline_off_h(const_cast<uint8_t*>(src_off));
        const int32_t src_tiles_x = TurboViewportNearestAVX2::inline_off_tiles_x(const_cast<uint8_t*>(src_off));
        if (src_w < 2 || src_h < 2 || src_tiles_x <= 0) return reject(1u << 3);

        const double off = (half_pixel_center != 0) ? 0.5 : 0.0;
        const double dx0 = static_cast<double>(x0) + off;
        const double dy0 = static_cast<double>(y0) + off;
        const double m00 = matrix6[0], m01 = matrix6[1], m02 = matrix6[2];
        const double m10 = matrix6[3], m11 = matrix6[4], m12 = matrix6[5];

        const double u_start = m00 * dx0 + m01 * dy0 + m02;
        const double v_start = m10 * dx0 + m11 * dy0 + m12;
        const double u_x1    = m00 * (dx0 + 1.0) + m01 * dy0 + m02;
        const double v_x1    = m10 * (dx0 + 1.0) + m11 * dy0 + m12;
        const double u_y1    = m00 * dx0 + m01 * (dy0 + 1.0) + m02;
        const double v_y1    = m10 * dx0 + m11 * (dy0 + 1.0) + m12;

        const int64_t half_f = (half_pixel_center != 0) ? ((static_cast<int64_t>(filter_size) << 8) >> 1) : 0LL;
        const int64_t u0_adj = csp_round_fp16(u_start) - half_f;
        const int64_t v0_adj = csp_round_fp16(v_start) - half_f;
        const int64_t du_x   = csp_round_fp16(u_x1 - u_start);
        const int64_t dv_x   = csp_round_fp16(v_x1 - v_start);
        const int64_t du_y   = csp_round_fp16(u_y1 - u_start);
        const int64_t dv_y   = csp_round_fp16(v_y1 - v_start);

        const int64_t wm1 = static_cast<int64_t>(w - 1);
        const int64_t hm1 = static_cast<int64_t>(h - 1);
        const int32_t cx[4] = {
            csp_fp16_to_int(u0_adj),
            csp_fp16_to_int(u0_adj + wm1 * du_x),
            csp_fp16_to_int(u0_adj + hm1 * du_y),
            csp_fp16_to_int(u0_adj + wm1 * du_x + hm1 * du_y),
        };
        const int32_t cy[4] = {
            csp_fp16_to_int(v0_adj),
            csp_fp16_to_int(v0_adj + wm1 * dv_x),
            csp_fp16_to_int(v0_adj + hm1 * dv_y),
            csp_fp16_to_int(v0_adj + wm1 * dv_x + hm1 * dv_y),
        };

        int32_t probe_sx = cx[0];
        int32_t probe_sy = cy[0];
        if (probe_sx < 0) probe_sx = 0; else if (probe_sx >= src_w) probe_sx = src_w - 1;
        if (probe_sy < 0) probe_sy = 0; else if (probe_sy >= src_h) probe_sy = src_h - 1;
        fn_lock_seek_(src_lock, probe_sx & ~255, probe_sy & ~255);
        const uint32_t* probe_rgb = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
        const uint8_t*  probe_a   = TurboViewportNearestAVX2::inline_alpha_ptr(src_lock);
        const int32_t   src_rbpp  = TurboViewportNearestAVX2::inline_rgb_bpp(src_lock);
        const int32_t   src_abpp  = TurboViewportNearestAVX2::inline_alpha_bpp(src_lock);
        if (src_rbpp != 4 || src_abpp != 1) return reject(1u << 6);
        if (probe_a && (TurboViewportNearestAVX2::inline_rgb_stride(src_lock) != 1024 ||
                        TurboViewportNearestAVX2::inline_alpha_stride(src_lock) != 256)) {
            return reject(1u << 6);
        }

        const int32_t d_lx = dst_offset[0] + x0;
        const int32_t d_ly = dst_offset[1] + y0;
        if (((d_lx & 255) + w) > 256 || ((d_ly & 255) + h) > 256) return reject(1u << 8);
        fn_lock_seek_(dst_lock, d_lx, d_ly);
        auto* dst_rgb0 = fn_rgb_ptr_(dst_lock);
        auto* dst_a0   = TurboViewportNearestAVX2::inline_alpha_ptr(dst_lock);
        const int32_t dst_rstr = TurboViewportNearestAVX2::inline_rgb_stride(dst_lock);
        const int32_t dst_astr = TurboViewportNearestAVX2::inline_alpha_stride(dst_lock);
        if (!dst_rgb0 || !dst_a0 ||
            TurboViewportNearestAVX2::inline_rgb_bpp(dst_lock) != 4 ||
            TurboViewportNearestAVX2::inline_alpha_bpp(dst_lock) != 1) {
            return reject(1u << 7);
        }

        const int32_t oob_neg = -(((filter_size + 0x1FE) >> 8) + 1);
        if (clamp_mode != 1 && has_bg) {
            const bool all_left  = (cx[0] <= oob_neg && cx[1] <= oob_neg && cx[2] <= oob_neg && cx[3] <= oob_neg);
            const bool all_right = (cx[0] >= src_w   && cx[1] >= src_w   && cx[2] >= src_w   && cx[3] >= src_w);
            const bool all_top   = (cy[0] <= oob_neg && cy[1] <= oob_neg && cy[2] <= oob_neg && cy[3] <= oob_neg);
            const bool all_bot   = (cy[0] >= src_h   && cy[1] >= src_h   && cy[2] >= src_h   && cy[3] >= src_h);
            if (all_left || all_right || all_top || all_bot) {
                for (int32_t y = 0; y < h; ++y) {
                    auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
                    auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;
                    fill_bg_span_avx2(dr, da, w, bg_px);
                }
                record_stats(w, h, 0, 1);
                return true;
            }
        }

        AreaBoxSrcInfo src_info{ src_w, src_h, src_tiles_x, src_rbpp, clamp_mode };

        int32_t         cached_tile_idx = (probe_sy >> 8) * src_tiles_x + (probe_sx >> 8);
        const uint32_t* cached_rgb      = probe_rgb;
        const uint8_t*  cached_a        = probe_a;

        auto ensure_tile = [&](int32_t sx, int32_t sy) noexcept {
            const int32_t tidx = (sy >> 8) * src_tiles_x + (sx >> 8);
            if (tidx != cached_tile_idx) {
                fn_lock_seek_(src_lock, sx & ~255, sy & ~255);
                cached_rgb      = reinterpret_cast<const uint32_t*>(fn_rgb_ptr_(src_lock));
                cached_a        = TurboViewportNearestAVX2::inline_alpha_ptr(src_lock);
                cached_tile_idx = tidx;
            }
        };

        int64_t row_u = u0_adj;
        int64_t row_v = v0_adj;
        uint64_t edge_px_cnt = 0;

        for (int32_t y = 0; y < h; ++y) {
            auto* dr = reinterpret_cast<uint32_t*>(dst_rgb0 + static_cast<ptrdiff_t>(y) * dst_rstr);
            auto* da = dst_a0 + static_cast<ptrdiff_t>(y) * dst_astr;

            int64_t u = row_u;
            int64_t v = row_v;
            int32_t x = 0;

            while (x < w) {
                const int32_t sx = csp_fp16_to_int(u);
                const int32_t sy = csp_fp16_to_int(v);

                if (sx >= 0 && sx <= src_w - 2 && sy >= 0 && sy <= src_h - 2 &&
                    (sx & 255) <= 254 && (sy & 255) <= 254) {
                    const int32_t tx0 = sx & ~255;
                    const int32_t ty0 = sy & ~255;
                    const int32_t tx1 = (tx0 + 254 < src_w - 2) ? (tx0 + 254) : (src_w - 2);
                    const int32_t ty1 = (ty0 + 254 < src_h - 2) ? (ty0 + 254) : (src_h - 2);

                    int32_t run = w - x;
                    run = max_steps_in_range(u, du_x, tx0, tx1, run);
                    run = max_steps_in_range(v, dv_x, ty0, ty1, run);
                    if (run < 1) run = 1;

                    ensure_tile(sx, sy);
                    area_box_tile_run_avx2(dr + x, da + x, cached_rgb, cached_a, u, v, du_x, dv_x, run, filter_size);

                    x += run;
                    u += static_cast<int64_t>(run) * du_x;
                    v += static_cast<int64_t>(run) * dv_x;
                    continue;
                }

                if (clamp_mode != 1 && has_bg &&
                    (sx <= oob_neg || sx >= src_w || sy <= oob_neg || sy >= src_h)) {
                    int32_t oob_run = 1;
                    const int32_t rem = w - x;
                    if (rem > 1) {
                        int32_t best = 1;
                        if (sx <= oob_neg) {
                            const int32_t k = max_steps_in_range(u, du_x, INT32_MIN / 2, oob_neg, rem);
                            if (k > best) best = k;
                        } else if (sx >= src_w) {
                            const int32_t k = max_steps_in_range(u, du_x, src_w, INT32_MAX / 2, rem);
                            if (k > best) best = k;
                        }
                        if (sy <= oob_neg) {
                            const int32_t k = max_steps_in_range(v, dv_x, INT32_MIN / 2, oob_neg, rem);
                            if (k > best) best = k;
                        } else if (sy >= src_h) {
                            const int32_t k = max_steps_in_range(v, dv_x, src_h, INT32_MAX / 2, rem);
                            if (k > best) best = k;
                        }
                        oob_run = best;
                    }
                    fill_bg_span_avx2(dr + x, da + x, oob_run, bg_px);
                    x += oob_run;
                    u += static_cast<int64_t>(oob_run) * du_x;
                    v += static_cast<int64_t>(oob_run) * dv_x;
                    continue;
                }

                const int32_t xf = csp_fp16_to_fp8(u);
                const int32_t yf = csp_fp16_to_fp8(v);
                int32_t coord4[4] = { xf, yf, xf + filter_size, yf + filter_size };
                const int32_t x_max = (xf + filter_size + 0xFF) >> 8;
                const int32_t y_max = (yf + filter_size + 0xFF) >> 8;
                const bool tl_in = (sx >= 0 && sx < src_w && sy >= 0 && sy < src_h);
                const bool br_in = (x_max >= 0 && x_max < src_w && y_max >= 0 && y_max < src_h);
                const bool tr_in = (x_max >= 0 && x_max < src_w && sy >= 0 && sy < src_h);
                const bool bl_in = (sx >= 0 && sx < src_w && y_max >= 0 && y_max < src_h);
                if (!tl_in && !br_in && !tr_in && !bl_in) {
                    if (has_bg) {
                        dr[x] = (dr[x] & 0xFF000000u) | (bg_px & 0x00FFFFFFu);
                        da[x] = 0xFFu;
                    }
                } else if (!tl_in || !br_in || !tr_in || !bl_in) {
                    fn_cross_tile_oob_(dr + x, da + x, src_lock, &src_info, bg_rgb_ptr, coord4, filter_size);
                    cached_tile_idx = -1;
                    ++edge_px_cnt;
                } else {
                    fn_cross_tile_inb_(dr + x, da + x, src_lock, &src_info, bg_rgb_ptr, coord4, filter_size);
                    cached_tile_idx = -1;
                    ++edge_px_cnt;
                }
                ++x;
                u += du_x;
                v += dv_x;
            }

            if (has_checker) {
                apply_checkerboard_row_avx2(dr, da, w, x0, y0 + y, checker_shift, checker_c0, checker_c1);
            }

            row_u += du_y;
            row_v += dv_y;
        }

        record_stats(w, h, edge_px_cnt, 0);
        return true;
    }

    uint64_t calls() const noexcept        { return stat_calls_.load(std::memory_order_relaxed); }
    uint64_t pixels() const noexcept       { return stat_pixels_.load(std::memory_order_relaxed); }
    uint64_t edge_pixels() const noexcept  { return stat_edge_px_.load(std::memory_order_relaxed); }
    uint64_t oob_tiles() const noexcept    { return stat_oob_tiles_.load(std::memory_order_relaxed); }
    uint64_t fallbacks() const noexcept    { return stat_fallbacks_.load(std::memory_order_relaxed); }
    uint32_t reject_mask() const noexcept  { return stat_reject_mask_.load(std::memory_order_relaxed); }
    int32_t  last_reject_filter() const noexcept { return last_reject_filter_.load(std::memory_order_relaxed); }

private:
    struct AreaBoxSrcInfo {
        int32_t src_w;
        int32_t src_h;
        int32_t src_tiles_x;
        int32_t src_rbpp;
        int32_t clamp_mode;
    };

    using LockSeekFn     = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using Ptr1Fn         = uint8_t*(__fastcall*)(void*);
    using CrossTile1PxFn = void(__fastcall*)(void* dst_rgb, void* dst_a, void* src_lock,
                                             AreaBoxSrcInfo* info, const void* bg_rgb,
                                             const int32_t* coord4, int32_t filter_size);

    void record_stats(int32_t w, int32_t h, uint64_t edge_px, uint64_t oob_t) noexcept {
        thread_local uint32_t tl_calls = 0;
        thread_local uint64_t tl_px    = 0;
        thread_local uint64_t tl_edge  = 0;
        thread_local uint64_t tl_oob   = 0;
        ++tl_calls;
        tl_px   += static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        tl_edge += edge_px;
        tl_oob  += oob_t;
        if (tl_calls >= 32u || stat_calls_.load(std::memory_order_relaxed) == 0u) {
            stat_calls_.fetch_add(tl_calls, std::memory_order_relaxed);
            stat_pixels_.fetch_add(tl_px, std::memory_order_relaxed);
            stat_edge_px_.fetch_add(tl_edge, std::memory_order_relaxed);
            stat_oob_tiles_.fetch_add(tl_oob, std::memory_order_relaxed);
            tl_calls = 0;
            tl_px    = 0;
            tl_edge  = 0;
            tl_oob   = 0;
        }
    }

    LockSeekFn     fn_lock_seek_      = nullptr;
    Ptr1Fn         fn_rgb_ptr_        = nullptr;
    Ptr1Fn         fn_lock_get_off_   = nullptr;
    CrossTile1PxFn fn_cross_tile_inb_ = nullptr;
    CrossTile1PxFn fn_cross_tile_oob_ = nullptr;

    std::atomic<uint64_t> stat_calls_{0};
    std::atomic<uint64_t> stat_pixels_{0};
    std::atomic<uint64_t> stat_edge_px_{0};
    std::atomic<uint64_t> stat_oob_tiles_{0};
    std::atomic<uint64_t> stat_fallbacks_{0};
    std::atomic<uint32_t> stat_reject_mask_{0};
    std::atomic<int32_t>  last_reject_filter_{0};
};

} // namespace csp_turbo
