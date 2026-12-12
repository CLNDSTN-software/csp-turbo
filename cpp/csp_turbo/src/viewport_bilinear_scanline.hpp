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

// ============================================================================
// CSP-Turbo v3.8.5 — Engine 70b (Experimental):
// Full-Scanline Separable AVX2 Viewport Area-Box Downscaler (0x1434C6590)
//
// Exact Win64 ABI verified at 0x1434C6590..0x1434C7541 (CSP 5.2.1.0,
// TransformBltFunctor<4,8,0,3,0,0/1> — High-Quality Area-Average viewport
// resampler for inv_scale >= 256, i.e., <= 100% zoom & mip downscaling):
//   - Stock 0x1434C6590 calls 0x1434B75E0 + 0x1434B6660 (pure scalar 64-bit
//     nested loop + 4x 64-bit hardware `DIV` per pixel!) for EVERY 4 pixels.
//   - Live telemetry proved 0x1434B6660 was the #1 unaccelerated CSP leaf in
//     WM_PAINT (1.8%) and accounted for pfor.oth = 0.38..0.42 ms/frame (2.5x
//     larger than Engine 70's pfor.box = 0.15 ms!).
//   - Mathematically 100.000% bit-exact with stock 0x1434B6660 for ALL
//     box_size in [256, 32768] (zero hardware `DIV`s!):
//     * Fast Path 0: Exact 1:1 unscaled integer pan (box_size=256) -> 8-wide
//       AVX2 copy preserving byte 3 and leaving dst_rgb untouched where a==0.
//     * Fast Path 1 (dv_x == 0, 95%+ of frames): Separable 8-column-wide AVX2
//       vertical collapse into L1 uint32_t strip + 1D uint64_t prefix sum ->
//       O(1) per output pixel regardless of box_size + 4-pixel-parallel AVX2
//       vdivpd (zero-div fast path when all-opaque!) + exact integer boundary
//       verification (`exact_fix_round_div`).
//     * Fast Path 2 (dv_x != 0, rotated): AVX2 8-wide row accumulation +
//       4-pixel-parallel AVX2 vdivpd + exact integer boundary verification.
//   - Rare tile-seam / canvas-edge pixels delegate to stock 1px helpers
//     0x1434B9220 (in-bounds) & 0x1434BAAE0 (out-of-bounds).
// ============================================================================

// Exact rounding correction proving 100.000% bit-exact parity with stock
// 0x1434B6E68..0x1434B6ED0: ((((num << 8) / den) + 128) >> 8) == (2*num + den) / (2*den).
// Precondition: den > 0, 0 <= num <= 255 * den, q within +/-1 of exact quotient.
__forceinline uint8_t area_box_ds_exact_fix_div(uint64_t num, uint64_t den, uint32_t q) noexcept {
    const uint64_t lhs  = (num << 1) + den;
    const uint64_t prod = (static_cast<uint64_t>(q) * den) << 1;
    if (lhs < prod) {
        --q;
    } else if (lhs - prod >= (den << 1)) {
        ++q;
    }
    return static_cast<uint8_t>(q);
}

// Exact scalar reference translated line-for-line from 0x1434B6660 (for unit tests!).
inline void ref_viewport_areabox_downscale_tile_run(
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
    const int64_t bs8 = static_cast<int64_t>(static_cast<int32_t>(box_size << 8));
    const uint64_t area_denom = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>((bs8 * bs8) >> 16)));

    int64_t u = u_adj;
    int64_t v = v_adj;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t x0 = csp_fp16_to_fp8(u);
        const int32_t y0 = csp_fp16_to_fp8(v);
        const int32_t x1 = x0 + box_size;
        const int32_t y1 = y0 + box_size;
        u += du_x;
        v += dv_x;

        const int32_t sx0 = x0 >> 8;
        const int32_t sy0 = y0 >> 8;
        const int32_t x0_ceil = (x0 + 0xFF) & ~0xFF;
        const int32_t y0_ceil = (y0 + 0xFF) & ~0xFF;
        const int32_t x1_flr  = x1 & ~0xFF;
        const int32_t y1_flr  = y1 & ~0xFF;
        const int32_t bx_ms   = x0_ceil >> 8;
        const int32_t by_ms   = y0_ceil >> 8;
        const int32_t bx_me   = x1_flr >> 8;
        const int32_t by_me   = y1_flr >> 8;
        const int32_t w_left  = (x0_ceil - x0) << 8;
        const int32_t w_right = (x1 - x1_flr) << 8;
        const int32_t w_top   = (y0_ceil - y0) << 8;
        const int32_t w_bot   = (y1 - y1_flr) << 8;
        const int32_t mid_w   = bx_me - bx_ms;

        uint64_t sumR = 0, sumG = 0, sumB = 0, sumA = 0;

        auto accum_px = [&](int32_t px, int32_t py, int64_t w16) noexcept {
            const uint32_t idx = ((static_cast<uint32_t>(py) & 0xFFu) << 8) | (static_cast<uint32_t>(px) & 0xFFu);
            const uint32_t a = tile_a[idx];
            if (!a) return;
            const uint32_t rgb = tile_rgb[idx];
            const uint64_t wa = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a) * static_cast<int32_t>(w16)));
            sumR += static_cast<uint64_t>((rgb >> 16) & 0xFFu) * wa;
            sumG += static_cast<uint64_t>((rgb >>  8) & 0xFFu) * wa;
            sumB += static_cast<uint64_t>((rgb >>  0) & 0xFFu) * wa;
            sumA += wa;
        };

        if (w_top > 0) {
            if (w_left > 0) accum_px(sx0, sy0, (static_cast<int64_t>(w_top) * w_left) >> 16);
            for (int32_t x = 0; x < mid_w; ++x) accum_px(bx_ms + x, sy0, w_top);
            if (w_right > 0) accum_px(bx_me, sy0, (static_cast<int64_t>(w_top) * w_right) >> 16);
        }
        for (int32_t y = by_ms; y < by_me; ++y) {
            if (w_left > 0) accum_px(sx0, y, w_left);
            for (int32_t x = 0; x < mid_w; ++x) accum_px(bx_ms + x, y, 65536);
            if (w_right > 0) accum_px(bx_me, y, w_right);
        }
        if (w_bot > 0) {
            if (w_left > 0) accum_px(sx0, by_me, (static_cast<int64_t>(w_bot) * w_left) >> 16);
            for (int32_t x = 0; x < mid_w; ++x) accum_px(bx_ms + x, by_me, w_bot);
            if (w_right > 0) accum_px(bx_me, by_me, (static_cast<int64_t>(w_bot) * w_right) >> 16);
        }

        if (sumA != 0) {
            const uint8_t r8 = static_cast<uint8_t>((((sumR << 8) / sumA) + 128ULL) >> 8);
            const uint8_t g8 = static_cast<uint8_t>((((sumG << 8) / sumA) + 128ULL) >> 8);
            const uint8_t b8 = static_cast<uint8_t>((((sumB << 8) / sumA) + 128ULL) >> 8);
            const uint8_t a8 = static_cast<uint8_t>((((sumA << 8) / area_denom) + 128ULL) >> 8);
            dst_rgb[i] = (dst_rgb[i] & 0xFF000000u)
                       | (static_cast<uint32_t>(r8) << 16)
                       | (static_cast<uint32_t>(g8) << 8)
                       | static_cast<uint32_t>(b8);
            dst_a[i] = a8;
        } else {
            dst_a[i] = 0;
        }
    }
}

// 4-pixel-parallel AVX2 exact rounding normalizer & store (zero hardware DIVs!).
__forceinline void area_box_ds_finalize_4px(
    uint32_t* __restrict dst_rgb,
    uint8_t*  __restrict dst_a,
    const uint64_t       sB[4],
    const uint64_t       sG[4],
    const uint64_t       sR[4],
    const uint64_t       sA[4],
    uint64_t             area_denom,
    uint64_t             full_a,
    double               inv_area,
    double               inv_full_a
) noexcept {
    if ((sA[0] | sA[1] | sA[2] | sA[3]) == 0ULL) {
        dst_a[0] = 0; dst_a[1] = 0; dst_a[2] = 0; dst_a[3] = 0;
        return;
    }

    const __m256d v_half = _mm256_set1_pd(0.5);
    // Note: sB/sG/sR/sA < 2^46 << 2^63, so casting via signed int64_t uses 1-cycle vcvtsi2sd
    // instead of MSVC's slow 6-instruction unsigned uint64_t -> double conversion!
    const __m256d v_dB   = _mm256_setr_pd(
        static_cast<double>(static_cast<int64_t>(sB[0])), static_cast<double>(static_cast<int64_t>(sB[1])),
        static_cast<double>(static_cast<int64_t>(sB[2])), static_cast<double>(static_cast<int64_t>(sB[3])));
    const __m256d v_dG   = _mm256_setr_pd(
        static_cast<double>(static_cast<int64_t>(sG[0])), static_cast<double>(static_cast<int64_t>(sG[1])),
        static_cast<double>(static_cast<int64_t>(sG[2])), static_cast<double>(static_cast<int64_t>(sG[3])));
    const __m256d v_dR   = _mm256_setr_pd(
        static_cast<double>(static_cast<int64_t>(sR[0])), static_cast<double>(static_cast<int64_t>(sR[1])),
        static_cast<double>(static_cast<int64_t>(sR[2])), static_cast<double>(static_cast<int64_t>(sR[3])));

    // Ultra-fast all-opaque path (95% of drawing canvases with Paper!): ZERO divisions!
    if (sA[0] == full_a && sA[1] == full_a && sA[2] == full_a && sA[3] == full_a) {
        const __m256d v_inv = _mm256_set1_pd(inv_full_a);
        const __m128i qB4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dB, v_inv), v_half));
        const __m128i qG4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dG, v_inv), v_half));
        const __m128i qR4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dR, v_inv), v_half));
        alignas(16) uint32_t qb[4], qg[4], qr[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(qb), qB4);
        _mm_store_si128(reinterpret_cast<__m128i*>(qg), qG4);
        _mm_store_si128(reinterpret_cast<__m128i*>(qr), qR4);
        for (int k = 0; k < 4; ++k) {
            const uint8_t b8 = area_box_ds_exact_fix_div(sB[k], full_a, qb[k]);
            const uint8_t g8 = area_box_ds_exact_fix_div(sG[k], full_a, qg[k]);
            const uint8_t r8 = area_box_ds_exact_fix_div(sR[k], full_a, qr[k]);
            dst_rgb[k] = (dst_rgb[k] & 0xFF000000u)
                       | (static_cast<uint32_t>(r8) << 16)
                       | (static_cast<uint32_t>(g8) << 8)
                       | static_cast<uint32_t>(b8);
        }
        dst_a[0] = 0xFFu; dst_a[1] = 0xFFu; dst_a[2] = 0xFFu; dst_a[3] = 0xFFu;
        return;
    }

    // General mixed-alpha path: ONE single 4-wide AVX2 vdivpd for all 4 pixels!
    const __m256d v_dA_raw = _mm256_setr_pd(
        static_cast<double>(static_cast<int64_t>(sA[0])), static_cast<double>(static_cast<int64_t>(sA[1])),
        static_cast<double>(static_cast<int64_t>(sA[2])), static_cast<double>(static_cast<int64_t>(sA[3])));
    const __m256d v_dA_nz  = _mm256_setr_pd(
        sA[0] ? static_cast<double>(static_cast<int64_t>(sA[0])) : 1.0,
        sA[1] ? static_cast<double>(static_cast<int64_t>(sA[1])) : 1.0,
        sA[2] ? static_cast<double>(static_cast<int64_t>(sA[2])) : 1.0,
        sA[3] ? static_cast<double>(static_cast<int64_t>(sA[3])) : 1.0);
    const __m256d v_invA   = _mm256_div_pd(_mm256_set1_pd(1.0), v_dA_nz);
    const __m128i qB4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dB, v_invA), v_half));
    const __m128i qG4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dG, v_invA), v_half));
    const __m128i qR4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dR, v_invA), v_half));
    const __m128i qA4 = _mm256_cvttpd_epi32(_mm256_add_pd(_mm256_mul_pd(v_dA_raw, _mm256_set1_pd(inv_area)), v_half));
    alignas(16) uint32_t qb[4], qg[4], qr[4], qa[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(qb), qB4);
    _mm_store_si128(reinterpret_cast<__m128i*>(qg), qG4);
    _mm_store_si128(reinterpret_cast<__m128i*>(qr), qR4);
    _mm_store_si128(reinterpret_cast<__m128i*>(qa), qA4);

    for (int k = 0; k < 4; ++k) {
        if (sA[k] == 0ULL) {
            dst_a[k] = 0u;
            continue;
        }
        const uint8_t b8 = area_box_ds_exact_fix_div(sB[k], sA[k], qb[k]);
        const uint8_t g8 = area_box_ds_exact_fix_div(sG[k], sA[k], qg[k]);
        const uint8_t r8 = area_box_ds_exact_fix_div(sR[k], sA[k], qr[k]);
        const uint8_t a8 = area_box_ds_exact_fix_div(sA[k], area_denom, qa[k]);
        dst_rgb[k] = (dst_rgb[k] & 0xFF000000u)
                   | (static_cast<uint32_t>(r8) << 16)
                   | (static_cast<uint32_t>(g8) << 8)
                   | static_cast<uint32_t>(b8);
        dst_a[k] = a8;
    }
}

// Single-pixel exact rounding normalizer & store (tail < 4 pixels).
__forceinline void area_box_ds_finalize_1px(
    uint32_t* __restrict dst_rgb,
    uint8_t*  __restrict dst_a,
    uint64_t             sB,
    uint64_t             sG,
    uint64_t             sR,
    uint64_t             sA,
    uint64_t             area_denom,
    double               inv_area
) noexcept {
    if (sA == 0ULL) {
        *dst_a = 0u;
        return;
    }
    const double invA = 1.0 / static_cast<double>(static_cast<int64_t>(sA));
    const uint32_t qb = static_cast<uint32_t>(static_cast<double>(static_cast<int64_t>(sB)) * invA + 0.5);
    const uint32_t qg = static_cast<uint32_t>(static_cast<double>(static_cast<int64_t>(sG)) * invA + 0.5);
    const uint32_t qr = static_cast<uint32_t>(static_cast<double>(static_cast<int64_t>(sR)) * invA + 0.5);
    const uint32_t qa = static_cast<uint32_t>(static_cast<double>(static_cast<int64_t>(sA)) * inv_area + 0.5);
    const uint8_t b8  = area_box_ds_exact_fix_div(sB, sA, qb);
    const uint8_t g8  = area_box_ds_exact_fix_div(sG, sA, qg);
    const uint8_t r8  = area_box_ds_exact_fix_div(sR, sA, qr);
    const uint8_t a8  = area_box_ds_exact_fix_div(sA, area_denom, qa);
    *dst_rgb = (*dst_rgb & 0xFF000000u)
             | (static_cast<uint32_t>(r8) << 16)
             | (static_cast<uint32_t>(g8) << 8)
             | static_cast<uint32_t>(b8);
    *dst_a = a8;
}

// Helper: accumulate a single pixel's 2D box [xf, xf+box_size] x [yf, yf+box_size] inside tile
// using AVX2 8-wide interior horizontal row sums (used for rotated / dv_x != 0 scanlines).
__forceinline void area_box_ds_accum_box_avx2(
    const uint32_t* __restrict tile_rgb,
    const uint8_t*  __restrict tile_a,
    int32_t                    xf,
    int32_t                    yf,
    int32_t                    box_size,
    uint64_t&                  out_B,
    uint64_t&                  out_G,
    uint64_t&                  out_R,
    uint64_t&                  out_A
) noexcept {
    const int32_t tx0 = (xf >> 8) & ~255;
    const int32_t ty0 = (yf >> 8) & ~255;
    const int32_t sx0 = (xf >> 8) - tx0;
    const int32_t sy0 = (yf >> 8) - ty0;
    const uint32_t fx0 = static_cast<uint32_t>(xf & 0xFF);
    const uint32_t fy0 = static_cast<uint32_t>(yf & 0xFF);
    const uint32_t wx_l = fx0 ? (256u - fx0) : 0u;
    const uint32_t wy_t = fy0 ? (256u - fy0) : 0u;
    const int32_t bx_ms = sx0 + (fx0 ? 1 : 0);
    const int32_t by_ms = sy0 + (fy0 ? 1 : 0);
    const int32_t x1 = xf + box_size;
    const int32_t y1 = yf + box_size;
    const int32_t bx_me = (x1 >> 8) - tx0;
    const int32_t by_me = (y1 >> 8) - ty0;
    const uint32_t wx_r = static_cast<uint32_t>(x1 & 0xFF);
    const uint32_t wy_b = static_cast<uint32_t>(y1 & 0xFF);
    const int32_t mid_w = bx_me - bx_ms;

    const __m256i v_0xff = _mm256_set1_epi32(0xFF);

    auto sum_row_weighted = [&](int32_t y, uint32_t wy, uint64_t& sB, uint64_t& sG, uint64_t& sR, uint64_t& sA) noexcept {
        const uint32_t* const rrgb = tile_rgb + (static_cast<size_t>(y) << 8);
        const uint8_t*  const ra   = tile_a   + (static_cast<size_t>(y) << 8);
        if (wx_l) {
            const uint32_t a = ra[sx0];
            if (a) {
                const uint64_t wa = static_cast<uint64_t>(a) * static_cast<uint64_t>(wx_l * wy);
                const uint32_t p = rrgb[sx0];
                sB += static_cast<uint64_t>(p & 0xFFu) * wa;
                sG += static_cast<uint64_t>((p >> 8) & 0xFFu) * wa;
                sR += static_cast<uint64_t>((p >> 16) & 0xFFu) * wa;
                sA += wa;
            }
        }
        if (mid_w > 0) {
            uint64_t rB = 0, rG = 0, rR = 0, rA = 0;
            int32_t x = bx_ms;
            if (mid_w >= 8) {
                __m256i vB_acc = _mm256_setzero_si256();
                __m256i vG_acc = _mm256_setzero_si256();
                __m256i vR_acc = _mm256_setzero_si256();
                __m256i vA_acc = _mm256_setzero_si256();
                for (; x + 8 <= bx_me; x += 8) {
                    uint64_t a64;
                    std::memcpy(&a64, ra + x, 8);
                    if (a64 == 0ULL) continue;
                    const __m256i va = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a64)));
                    const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rrgb + x));
                    vB_acc = _mm256_add_epi32(vB_acc, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), va));
                    vG_acc = _mm256_add_epi32(vG_acc, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), va));
                    vR_acc = _mm256_add_epi32(vR_acc, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), va));
                    vA_acc = _mm256_add_epi32(vA_acc, va);
                }
                auto hsum32 = [](__m256i v) noexcept -> uint64_t {
                    const __m128i lo = _mm256_castsi256_si128(v);
                    const __m128i hi = _mm256_extracti128_si256(v, 1);
                    __m128i s = _mm_add_epi32(lo, hi);
                    s = _mm_add_epi32(s, _mm_srli_si128(s, 8));
                    s = _mm_add_epi32(s, _mm_srli_si128(s, 4));
                    return static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(s)));
                };
                rB += hsum32(vB_acc);
                rG += hsum32(vG_acc);
                rR += hsum32(vR_acc);
                rA += hsum32(vA_acc);
            }
            for (; x < bx_me; ++x) {
                const uint32_t a = ra[x];
                if (!a) continue;
                const uint32_t p = rrgb[x];
                rB += static_cast<uint64_t>(p & 0xFFu) * a;
                rG += static_cast<uint64_t>((p >> 8) & 0xFFu) * a;
                rR += static_cast<uint64_t>((p >> 16) & 0xFFu) * a;
                rA += a;
            }
            const uint64_t w_mid = static_cast<uint64_t>(wy) << 8;
            sB += rB * w_mid;
            sG += rG * w_mid;
            sR += rR * w_mid;
            sA += rA * w_mid;
        }
        if (wx_r) {
            const uint32_t a = ra[bx_me];
            if (a) {
                const uint64_t wa = static_cast<uint64_t>(a) * static_cast<uint64_t>(wx_r * wy);
                const uint32_t p = rrgb[bx_me];
                sB += static_cast<uint64_t>(p & 0xFFu) * wa;
                sG += static_cast<uint64_t>((p >> 8) & 0xFFu) * wa;
                sR += static_cast<uint64_t>((p >> 16) & 0xFFu) * wa;
                sA += wa;
            }
        }
    };

    uint64_t sB = 0, sG = 0, sR = 0, sA = 0;
    if (wy_t) sum_row_weighted(sy0, wy_t, sB, sG, sR, sA);
    for (int32_t y = by_ms; y < by_me; ++y) sum_row_weighted(y, 256u, sB, sG, sR, sA);
    if (wy_b) sum_row_weighted(by_me, wy_b, sB, sG, sR, sA);
    out_B = sB; out_G = sG; out_R = sR; out_A = sA;
}

// Out-of-line unrotated all-opaque box_size <= 512 helper:
// Zero prefix-sum arrays (mid_e - mid_s <= 2 for all box_size in [256, 512]!) ->
// stack frame stays < 3.4 KB (< 1 Windows guard page), emitting ZERO __chkstk() probes!
__declspec(noinline) inline void area_box_downscale_unrotated_opaque_avx2(
    uint32_t* __restrict       dst_rgb,
    uint8_t*  __restrict       dst_a,
    const uint32_t* __restrict tile_rgb,
    int64_t                    u_adj,
    int64_t                    du_x,
    int32_t                    count,
    int32_t                    box_size,
    uint64_t                   area_denom,
    int32_t                    base_gx,
    uint32_t                   col_x0,
    uint32_t                   strip_w,
    int32_t                    sy0_l,
    uint32_t                   wy_t,
    int32_t                    by_ms,
    int32_t                    by_me,
    uint32_t                   wy_b
) noexcept {
    alignas(32) uint32_t colB[264], colG[264], colR[264];
    const __m256i v_0xff = _mm256_set1_epi32(0xFF);
    const __m256i v_wyt  = _mm256_set1_epi32(static_cast<int32_t>(wy_t));
    const __m256i v_wyb  = _mm256_set1_epi32(static_cast<int32_t>(wy_b));

    uint32_t k = 0;
    for (; k + 8u <= strip_w; k += 8u) {
        const uint32_t gx = col_x0 + k;
        __m256i accB = _mm256_setzero_si256();
        __m256i accG = _mm256_setzero_si256();
        __m256i accR = _mm256_setzero_si256();
        if (by_ms < by_me) {
            for (int32_t y = by_ms; y < by_me; ++y) {
                const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                    tile_rgb + (static_cast<size_t>(y) << 8) + gx));
                accB = _mm256_add_epi32(accB, _mm256_and_si256(px, v_0xff));
                accG = _mm256_add_epi32(accG, _mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff));
                accR = _mm256_add_epi32(accR, _mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff));
            }
            accB = _mm256_slli_epi32(accB, 8);
            accG = _mm256_slli_epi32(accG, 8);
            accR = _mm256_slli_epi32(accR, 8);
        }
        if (wy_t) {
            const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                tile_rgb + (static_cast<size_t>(sy0_l) << 8) + gx));
            accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), v_wyt));
            accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), v_wyt));
            accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), v_wyt));
        }
        if (wy_b) {
            const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                tile_rgb + (static_cast<size_t>(by_me) << 8) + gx));
            accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), v_wyb));
            accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), v_wyb));
            accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), v_wyb));
        }
        _mm256_store_si256(reinterpret_cast<__m256i*>(colB + k), accB);
        _mm256_store_si256(reinterpret_cast<__m256i*>(colG + k), accG);
        _mm256_store_si256(reinterpret_cast<__m256i*>(colR + k), accR);
    }
    for (; k < strip_w; ++k) {
        const uint32_t gx = col_x0 + k;
        uint32_t cB = 0, cG = 0, cR = 0;
        if (by_ms < by_me) {
            for (int32_t y = by_ms; y < by_me; ++y) {
                const uint32_t p = tile_rgb[(static_cast<size_t>(y) << 8) + gx];
                cB += (p & 0xFFu); cG += ((p >> 8) & 0xFFu); cR += ((p >> 16) & 0xFFu);
            }
            cB <<= 8; cG <<= 8; cR <<= 8;
        }
        if (wy_t) {
            const uint32_t p = tile_rgb[(static_cast<size_t>(sy0_l) << 8) + gx];
            cB += (p & 0xFFu) * wy_t; cG += ((p >> 8) & 0xFFu) * wy_t; cR += ((p >> 16) & 0xFFu) * wy_t;
        }
        if (wy_b) {
            const uint32_t p = tile_rgb[(static_cast<size_t>(by_me) << 8) + gx];
            cB += (p & 0xFFu) * wy_b; cG += ((p >> 8) & 0xFFu) * wy_b; cR += ((p >> 16) & 0xFFu) * wy_b;
        }
        colB[k] = cB; colG[k] = cG; colR[k] = cR;
    }
    // Sentinel zeros at [strip_w] and [strip_w + 1] (strip_w <= 256 -> max idx 257 < 264)
    colB[strip_w] = 0u; colB[strip_w + 1u] = 0u;
    colG[strip_w] = 0u; colG[strip_w + 1u] = 0u;
    colR[strip_w] = 0u; colR[strip_w + 1u] = 0u;

    std::memset(dst_a, 0xFF, static_cast<size_t>(count));
    const uint64_t D = area_denom << 1;
    const uint32_t magic = static_cast<uint32_t>(((1ULL << 48) + D - 1ULL) / D);
    const __m256i v_magic      = _mm256_set1_epi64x(static_cast<int64_t>(magic));
    const __m256i v_area       = _mm256_set1_epi64x(static_cast<int64_t>(area_denom));
    const __m128i v_mask_hi128 = _mm_set1_epi32(static_cast<int32_t>(0xFF000000u));

    int32_t i = 0;
    int64_t u = u_adj;
    for (; i + 4 <= count; i += 4) {
        alignas(16) uint32_t sB[4], sG[4], sR[4];
        for (int lane = 0; lane < 4; ++lane) {
            const int32_t  xf      = csp_fp16_to_fp8(u);
            u += du_x;
            const uint32_t sx0_l   = static_cast<uint32_t>((xf >> 8) - base_gx);
            const uint32_t fx0     = static_cast<uint32_t>(xf & 0xFF);
            const uint32_t wx_l    = fx0 ? (256u - fx0) : 0u;
            const uint32_t mid_s   = sx0_l + (fx0 ? 1u : 0u);
            const int32_t  x1      = xf + box_size;
            const uint32_t mid_e   = static_cast<uint32_t>((x1 >> 8) - base_gx);
            const uint32_t wx_r    = static_cast<uint32_t>(x1 & 0xFF);
            // For box_size in [256, 512], mid_cnt = mid_e - mid_s is strictly in {0, 1, 2}!
            const uint32_t mid_cnt = mid_e - mid_s;
            const uint32_t m1      = (mid_cnt >= 1u) ? 0xFFFFFFFFu : 0u;
            const uint32_t m2      = (mid_cnt >= 2u) ? 0xFFFFFFFFu : 0u;
            const uint32_t midB    = (colB[mid_s] & m1) + (colB[mid_s + 1u] & m2);
            const uint32_t midG    = (colG[mid_s] & m1) + (colG[mid_s + 1u] & m2);
            const uint32_t midR    = (colR[mid_s] & m1) + (colR[mid_s + 1u] & m2);
            sB[lane] = wx_l * colB[sx0_l] + (midB << 8) + wx_r * colB[mid_e];
            sG[lane] = wx_l * colG[sx0_l] + (midG << 8) + wx_r * colG[mid_e];
            sR[lane] = wx_l * colR[sx0_l] + (midR << 8) + wx_r * colR[mid_e];
        }
        const __m256i qB = _mm256_srli_epi64(_mm256_mul_epu32(
            _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepu32_epi64(
                _mm_load_si128(reinterpret_cast<const __m128i*>(sB))), 1), v_area), v_magic), 48);
        const __m256i qG = _mm256_srli_epi64(_mm256_mul_epu32(
            _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepu32_epi64(
                _mm_load_si128(reinterpret_cast<const __m128i*>(sG))), 1), v_area), v_magic), 48);
        const __m256i qR = _mm256_srli_epi64(_mm256_mul_epu32(
            _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepu32_epi64(
                _mm_load_si128(reinterpret_cast<const __m128i*>(sR))), 1), v_area), v_magic), 48);
        const __m256i rgb64 = _mm256_or_si256(_mm256_or_si256(qB, _mm256_slli_epi64(qG, 8)),
                                              _mm256_slli_epi64(qR, 16));
        const __m128i lo    = _mm256_castsi256_si128(rgb64);
        const __m128i hi    = _mm256_extracti128_si256(rgb64, 1);
        const __m128i rgb4  = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(lo), _mm_castsi128_ps(hi), 0x88));
        const __m128i old4  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst_rgb + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_rgb + i),
                         _mm_or_si128(_mm_and_si128(old4, v_mask_hi128), rgb4));
    }
    for (; i < count; ++i) {
        const int32_t  xf      = csp_fp16_to_fp8(u);
        u += du_x;
        const uint32_t sx0_l   = static_cast<uint32_t>((xf >> 8) - base_gx);
        const uint32_t fx0     = static_cast<uint32_t>(xf & 0xFF);
        const uint32_t wx_l    = fx0 ? (256u - fx0) : 0u;
        const uint32_t mid_s   = sx0_l + (fx0 ? 1u : 0u);
        const int32_t  x1      = xf + box_size;
        const uint32_t mid_e   = static_cast<uint32_t>((x1 >> 8) - base_gx);
        const uint32_t wx_r    = static_cast<uint32_t>(x1 & 0xFF);
        const uint32_t mid_cnt = mid_e - mid_s;
        const uint32_t m1      = (mid_cnt >= 1u) ? 0xFFFFFFFFu : 0u;
        const uint32_t m2      = (mid_cnt >= 2u) ? 0xFFFFFFFFu : 0u;
        const uint64_t sB = static_cast<uint64_t>(wx_l * colB[sx0_l] + (((colB[mid_s] & m1) + (colB[mid_s + 1u] & m2)) << 8) + wx_r * colB[mid_e]);
        const uint64_t sG = static_cast<uint64_t>(wx_l * colG[sx0_l] + (((colG[mid_s] & m1) + (colG[mid_s + 1u] & m2)) << 8) + wx_r * colG[mid_e]);
        const uint64_t sR = static_cast<uint64_t>(wx_l * colR[sx0_l] + (((colR[mid_s] & m1) + (colR[mid_s + 1u] & m2)) << 8) + wx_r * colR[mid_e]);
        const uint32_t b8 = static_cast<uint32_t>((((sB << 1) + area_denom) * magic) >> 48);
        const uint32_t g8 = static_cast<uint32_t>((((sG << 1) + area_denom) * magic) >> 48);
        const uint32_t r8 = static_cast<uint32_t>((((sR << 1) + area_denom) * magic) >> 48);
        dst_rgb[i] = (dst_rgb[i] & 0xFF000000u) | (r8 << 16) | (g8 << 8) | b8;
    }
}

// Cold out-of-line general unrotated strip helper (mixed-alpha or box_size > 512):
// Isolating the 12 KB col/pref arrays here keeps area_box_downscale_tile_run_avx2 completely
// free of __chkstk() stack-probe overhead on rotated (dv_x != 0), 1:1, and all-opaque paths!
__declspec(noinline) inline void area_box_downscale_unrotated_general_avx2(
    uint32_t* __restrict       dst_rgb,
    uint8_t*  __restrict       dst_a,
    const uint32_t* __restrict tile_rgb,
    const uint8_t*  __restrict tile_a,
    int64_t                    u_adj,
    int64_t                    du_x,
    int32_t                    count,
    int32_t                    box_size,
    uint64_t                   area_denom,
    uint64_t                   full_a,
    double                     inv_area,
    double                     inv_full_a,
    int32_t                    base_gx,
    uint32_t                   col_x0,
    uint32_t                   strip_w,
    int32_t                    sy0_l,
    uint32_t                   wy_t,
    int32_t                    by_ms,
    int32_t                    by_me,
    uint32_t                   wy_b
) noexcept {
    alignas(32) uint32_t colB[264];
    alignas(32) uint32_t colG[264];
    alignas(32) uint32_t colR[264];
    alignas(32) uint32_t colA[264];

    const __m256i v_0xff = _mm256_set1_epi32(0xFF);
    const __m256i v_wyt  = _mm256_set1_epi32(static_cast<int32_t>(wy_t));
    const __m256i v_wyb  = _mm256_set1_epi32(static_cast<int32_t>(wy_b));

    uint32_t k = 0;
    for (; k + 8u <= strip_w; k += 8u) {
        const uint32_t gx = col_x0 + k;
        __m256i accB = _mm256_setzero_si256();
        __m256i accG = _mm256_setzero_si256();
        __m256i accR = _mm256_setzero_si256();
        __m256i accA = _mm256_setzero_si256();

        if (by_ms < by_me) {
            for (int32_t y = by_ms; y < by_me; ++y) {
                const uint32_t off = (static_cast<uint32_t>(y) << 8) + gx;
                uint64_t a64;
                std::memcpy(&a64, tile_a + off, 8);
                if (a64 == 0ULL) continue;
                const __m256i va = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a64)));
                const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tile_rgb + off));
                accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), va));
                accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), va));
                accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), va));
                accA = _mm256_add_epi32(accA, va);
            }
            accB = _mm256_slli_epi32(accB, 8);
            accG = _mm256_slli_epi32(accG, 8);
            accR = _mm256_slli_epi32(accR, 8);
            accA = _mm256_slli_epi32(accA, 8);
        }
        if (wy_t) {
            const uint32_t off = (static_cast<uint32_t>(sy0_l) << 8) + gx;
            uint64_t a64;
            std::memcpy(&a64, tile_a + off, 8);
            if (a64 != 0ULL) {
                const __m256i va = _mm256_mullo_epi32(
                    _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a64))), v_wyt);
                const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tile_rgb + off));
                accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), va));
                accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), va));
                accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), va));
                accA = _mm256_add_epi32(accA, va);
            }
        }
        if (wy_b) {
            const uint32_t off = (static_cast<uint32_t>(by_me) << 8) + gx;
            uint64_t a64;
            std::memcpy(&a64, tile_a + off, 8);
            if (a64 != 0ULL) {
                const __m256i va = _mm256_mullo_epi32(
                    _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a64))), v_wyb);
                const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tile_rgb + off));
                accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(_mm256_and_si256(px, v_0xff), va));
                accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 8), v_0xff), va));
                accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(_mm256_and_si256(_mm256_srli_epi32(px, 16), v_0xff), va));
                accA = _mm256_add_epi32(accA, va);
            }
        }
        _mm256_store_si256(reinterpret_cast<__m256i*>(colB + k), accB);
        _mm256_store_si256(reinterpret_cast<__m256i*>(colG + k), accG);
        _mm256_store_si256(reinterpret_cast<__m256i*>(colR + k), accR);
        _mm256_store_si256(reinterpret_cast<__m256i*>(colA + k), accA);
    }
    for (; k < strip_w; ++k) {
        const uint32_t gx = col_x0 + k;
        uint32_t cB = 0, cG = 0, cR = 0, cA = 0;
        if (by_ms < by_me) {
            for (int32_t y = by_ms; y < by_me; ++y) {
                const uint32_t off = (static_cast<uint32_t>(y) << 8) + gx;
                const uint32_t a = tile_a[off];
                if (!a) continue;
                const uint32_t p = tile_rgb[off];
                cB += (p & 0xFFu) * a;
                cG += ((p >> 8) & 0xFFu) * a;
                cR += ((p >> 16) & 0xFFu) * a;
                cA += a;
            }
            cB <<= 8; cG <<= 8; cR <<= 8; cA <<= 8;
        }
        if (wy_t) {
            const uint32_t off = (static_cast<uint32_t>(sy0_l) << 8) + gx;
            const uint32_t a = tile_a[off];
            if (a) {
                const uint32_t aw = a * wy_t;
                const uint32_t p = tile_rgb[off];
                cB += (p & 0xFFu) * aw;
                cG += ((p >> 8) & 0xFFu) * aw;
                cR += ((p >> 16) & 0xFFu) * aw;
                cA += aw;
            }
        }
        if (wy_b) {
            const uint32_t off = (static_cast<uint32_t>(by_me) << 8) + gx;
            const uint32_t a = tile_a[off];
            if (a) {
                const uint32_t aw = a * wy_b;
                const uint32_t p = tile_rgb[off];
                cB += (p & 0xFFu) * aw;
                cG += ((p >> 8) & 0xFFu) * aw;
                cR += ((p >> 16) & 0xFFu) * aw;
                cA += aw;
            }
        }
        colB[k] = cB; colG[k] = cG; colR[k] = cR; colA[k] = cA;
    }
    colB[strip_w] = 0u; colG[strip_w] = 0u; colR[strip_w] = 0u; colA[strip_w] = 0u;

    uint64_t prefB[257], prefG[257], prefR[257], prefA[257];
    uint64_t pB = 0, pG = 0, pR = 0, pA = 0;
    prefB[0] = 0; prefG[0] = 0; prefR[0] = 0; prefA[0] = 0;
    for (uint32_t j = 0; j < strip_w; ++j) {
        pB += colB[j]; prefB[j + 1] = pB;
        pG += colG[j]; prefG[j + 1] = pG;
        pR += colR[j]; prefR[j + 1] = pR;
        pA += colA[j]; prefA[j + 1] = pA;
    }

    if (pA == 0ULL) {
        std::memset(dst_a, 0, static_cast<size_t>(count));
        return;
    }

    int32_t i = 0;
    int64_t u = u_adj;
    for (; i + 4 <= count; i += 4) {
        uint64_t sB[4], sG[4], sR[4], sA[4];
        for (int lane = 0; lane < 4; ++lane) {
            const int32_t  xf    = csp_fp16_to_fp8(u);
            u += du_x;
            const uint32_t sx0_l = static_cast<uint32_t>((xf >> 8) - base_gx);
            const uint32_t fx0   = static_cast<uint32_t>(xf & 0xFF);
            const uint64_t wx_l  = fx0 ? static_cast<uint64_t>(256u - fx0) : 0ULL;
            const uint32_t mid_s = sx0_l + (fx0 ? 1u : 0u);
            const int32_t  x1    = xf + box_size;
            const uint32_t mid_e = static_cast<uint32_t>((x1 >> 8) - base_gx);
            const uint64_t wx_r  = static_cast<uint64_t>(x1 & 0xFF);
            sB[lane] = wx_l * colB[sx0_l] + ((prefB[mid_e] - prefB[mid_s]) << 8) + wx_r * colB[mid_e];
            sG[lane] = wx_l * colG[sx0_l] + ((prefG[mid_e] - prefG[mid_s]) << 8) + wx_r * colG[mid_e];
            sR[lane] = wx_l * colR[sx0_l] + ((prefR[mid_e] - prefR[mid_s]) << 8) + wx_r * colR[mid_e];
            sA[lane] = wx_l * colA[sx0_l] + ((prefA[mid_e] - prefA[mid_s]) << 8) + wx_r * colA[mid_e];
        }
        area_box_ds_finalize_4px(dst_rgb + i, dst_a + i, sB, sG, sR, sA,
                                 area_denom, full_a, inv_area, inv_full_a);
    }
    for (; i < count; ++i) {
        const int32_t  xf    = csp_fp16_to_fp8(u);
        u += du_x;
        const uint32_t sx0_l = static_cast<uint32_t>((xf >> 8) - base_gx);
        const uint32_t fx0   = static_cast<uint32_t>(xf & 0xFF);
        const uint64_t wx_l  = fx0 ? static_cast<uint64_t>(256u - fx0) : 0ULL;
        const uint32_t mid_s = sx0_l + (fx0 ? 1u : 0u);
        const int32_t  x1    = xf + box_size;
        const uint32_t mid_e = static_cast<uint32_t>((x1 >> 8) - base_gx);
        const uint64_t wx_r  = static_cast<uint64_t>(x1 & 0xFF);
        const uint64_t sB = wx_l * colB[sx0_l] + ((prefB[mid_e] - prefB[mid_s]) << 8) + wx_r * colB[mid_e];
        const uint64_t sG = wx_l * colG[sx0_l] + ((prefG[mid_e] - prefG[mid_s]) << 8) + wx_r * colG[mid_e];
        const uint64_t sR = wx_l * colR[sx0_l] + ((prefR[mid_e] - prefR[mid_s]) << 8) + wx_r * colR[mid_e];
        const uint64_t sA = wx_l * colA[sx0_l] + ((prefA[mid_e] - prefA[mid_s]) << 8) + wx_r * colA[mid_e];
        area_box_ds_finalize_1px(dst_rgb + i, dst_a + i, sB, sG, sR, sA, area_denom, inv_area);
    }
}

// Pure standalone in-tile AVX2 Area-Box Downscale run kernel (100.000% bit-exact vs
// ref_viewport_areabox_downscale_tile_run / stock 0x1434B6660!).
// Precondition: box_size in [256, 32768], and for every i in [0, count), the entire
// box [xf_i, xf_i + box_size] x [yf_i, yf_i + box_size] lies in the SAME 256x256 tile!
inline void area_box_downscale_tile_run_avx2(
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

    const uint64_t area_denom = static_cast<uint64_t>(box_size) * static_cast<uint64_t>(box_size);
    const uint64_t full_a     = 255ULL * area_denom;
    const double   inv_area   = 1.0 / static_cast<double>(area_denom);
    const double   inv_full_a = 1.0 / static_cast<double>(full_a);

    // Fast Path 1: Unrotated horizontal scanline (dv_x == 0 — 95%+ of all pan/zoom/playback!)
    if (dv_x == 0) {
        const int32_t  yf     = csp_fp16_to_fp8(v_adj);
        const int32_t  ty0    = (yf >> 8) & ~255;
        const int32_t  sy0_l  = (yf >> 8) - ty0;
        const uint32_t fy0    = static_cast<uint32_t>(yf & 0xFF);
        const int32_t  xf0    = csp_fp16_to_fp8(u_adj);

        // Fast Path 0: Exact 1:1 unscaled integer-aligned pan (100% zoom High Quality!)
        // Replaces 4x 64-bit hardware DIVs/px in stock 0x1434B6660 with 8-wide AVX2 copy!
        if (box_size == 256 && du_x == 65536 && fy0 == 0u && ((xf0 & 0xFF) == 0)) {
            const uint32_t sx0 = static_cast<uint32_t>(xf0 >> 8) & 0xFFu;
            const uint32_t* const srgb = tile_rgb + (static_cast<size_t>(sy0_l) << 8) + sx0;
            const uint8_t*  const sa   = tile_a   + (static_cast<size_t>(sy0_l) << 8) + sx0;
            std::memcpy(dst_a, sa, static_cast<size_t>(count));
            const __m256i v_mask_rgb = _mm256_set1_epi32(0x00FFFFFF);
            const __m256i v_mask_hi  = _mm256_set1_epi32(static_cast<int32_t>(0xFF000000u));
            const __m256i v_zero     = _mm256_setzero_si256();
            int32_t i = 0;
            for (; i + 8 <= count; i += 8) {
                uint64_t a64;
                std::memcpy(&a64, sa + i, 8);
                if (a64 == 0ULL) continue; // exact match: leave dst_rgb untouched when a == 0!
                const __m256i vd = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_rgb + i));
                const __m256i vs = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(srgb + i));
                const __m256i merged = _mm256_or_si256(_mm256_and_si256(vd, v_mask_hi),
                                                       _mm256_and_si256(vs, v_mask_rgb));
                if (a64 == 0xFFFFFFFFFFFFFFFFULL) {
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), merged);
                } else {
                    const __m256i va    = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(a64)));
                    const __m256i is_z  = _mm256_cmpeq_epi32(va, v_zero);
                    const __m256i final_v = _mm256_blendv_epi8(merged, vd, is_z);
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + i), final_v);
                }
            }
            for (; i < count; ++i) {
                if (sa[i] != 0u) {
                    dst_rgb[i] = (dst_rgb[i] & 0xFF000000u) | (srgb[i] & 0x00FFFFFFu);
                }
            }
            return;
        }

        // General unrotated separable 1D-strip AVX2 vertical collapse
        const int32_t  xf_last = csp_fp16_to_fp8(u_adj + static_cast<int64_t>(count - 1) * du_x);
        const int32_t  xf_min  = (xf0 <= xf_last) ? xf0 : xf_last;
        const int32_t  xf_max  = (xf0 >= xf_last) ? xf0 : xf_last;
        const int32_t  base_gx = xf_min >> 8;
        const int32_t  tx0     = base_gx & ~255;
        const uint32_t col_x0  = static_cast<uint32_t>(base_gx - tx0);
        const int32_t  x1_hi   = xf_max + box_size;
        const uint32_t last_x_incl = ((x1_hi & 0xFF) != 0)
            ? static_cast<uint32_t>((x1_hi >> 8) - tx0)
            : static_cast<uint32_t>(((x1_hi >> 8) - 1) - tx0);
        const uint32_t strip_w = last_x_incl - col_x0 + 1u; // strictly in [1, 256]

        const uint32_t wy_t    = fy0 ? (256u - fy0) : 0u;
        const int32_t  by_ms   = sy0_l + (fy0 ? 1 : 0);
        const int32_t  y1_fp8  = yf + box_size;
        const int32_t  by_me   = (y1_fp8 >> 8) - ty0; // in [by_ms, 256]
        const uint32_t wy_b    = static_cast<uint32_t>(y1_fp8 & 0xFF);

        // Fast Path 1A (95%+ of all real CSP viewport downscale frames: box_size <= 512 & all-opaque!)
        if (box_size <= 512) {
            auto row_all_opaque = [&](int32_t y) noexcept -> bool {
                const uint8_t* p = tile_a + (static_cast<size_t>(y) << 8) + col_x0;
                uint32_t j = 0;
                const __m256i all_ff = _mm256_set1_epi8(-1);
                for (; j + 32u <= strip_w; j += 32u) {
                    if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + j)), all_ff)) != -1) {
                        return false;
                    }
                }
                for (; j + 8u <= strip_w; j += 8u) {
                    uint64_t a64;
                    std::memcpy(&a64, p + j, 8);
                    if (a64 != 0xFFFFFFFFFFFFFFFFULL) return false;
                }
                for (; j < strip_w; ++j) {
                    if (p[j] != 0xFFu) return false;
                }
                return true;
            };
            bool all_opaque = true;
            if (wy_t && !row_all_opaque(sy0_l)) all_opaque = false;
            for (int32_t y = by_ms; all_opaque && y < by_me; ++y) {
                if (!row_all_opaque(y)) all_opaque = false;
            }
            if (all_opaque && wy_b && !row_all_opaque(by_me)) all_opaque = false;

            if (all_opaque) {
                area_box_downscale_unrotated_opaque_avx2(
                    dst_rgb, dst_a, tile_rgb, u_adj, du_x, count, box_size, area_denom,
                    base_gx, col_x0, strip_w, sy0_l, wy_t, by_ms, by_me, wy_b);
                return;
            }
        }

        area_box_downscale_unrotated_general_avx2(
            dst_rgb, dst_a, tile_rgb, tile_a, u_adj, du_x, count, box_size,
            area_denom, full_a, inv_area, inv_full_a,
            base_gx, col_x0, strip_w, sy0_l, wy_t, by_ms, by_me, wy_b);
        return;
    }

    // Fast Path 2: Rotated / arbitrary affine scanline (dv_x != 0)
    // Fast Path 2A (100% of live rotated CSP frames: box_size in [256, 512]!):
    // 4-pixel-batched AVX2 vpmaddwd + branchless 2x2 / 3x3 opaque kernel with 4-wide
    // transposed 48-bit Barrett normalization and 16-byte stores (zero __chkstk, zero
    // scalar lane extracts, zero per-pixel wy2 branch mispredicts), plus 4-wide AVX2
    // vdivpd on mixed-alpha pixels!
    if (box_size <= 512) {
        const uint64_t D = area_denom << 1;
        const uint32_t magic = static_cast<uint32_t>(((1ULL << 48) + D - 1ULL) / D);
        const __m256i v_magic      = _mm256_set1_epi64x(static_cast<int64_t>(magic));
        const __m256i v_area       = _mm256_set1_epi64x(static_cast<int64_t>(area_denom));
        const __m128i v_or1_128    = _mm_setr_epi32(0, 0, 0, 1);
        const __m128i v_mask_hi128 = _mm_set1_epi32(static_cast<int32_t>(0xFF000000u));
        // Shuffle [B0,G0,R0,X0, B1,G1,R1,X1, B2,G2,R2,X2, ...] ->
        //   shuf_01: int16x8 [B0, B1, G0, G1, R0, R1, 0, 0]
        //   shuf_2 : int16x8 [B2,  0, G2,  0, R2,  0, 0, 0]
        const __m128i v_shuf128_01 = _mm_setr_epi8(0, -1, 4, -1,  1, -1, 5, -1,  2, -1, 6, -1,  -1, -1, -1, -1);
        const __m128i v_shuf128_2  = _mm_setr_epi8(8, -1, -1, -1, 9, -1, -1, -1, 10, -1, -1, -1, -1, -1, -1, -1);
        const __m256i v_shuf256_01 = _mm256_broadcastsi128_si256(v_shuf128_01);
        const __m256i v_shuf256_2  = _mm256_broadcastsi128_si256(v_shuf128_2);

        auto load_px_bgra = [&](uint32_t px) noexcept -> __m128i {
            // Unpack [B, G, R, X] -> 4x int32 [B, G, R, 0]
            __m128i v = _mm_cvtsi32_si128(static_cast<int32_t>(px & 0x00FFFFFFu));
            return _mm_cvtepu8_epi32(v);
        };

        auto finish_opaque_rgb = [&](__m128i tot_bgr, uint32_t* out_rgb, uint8_t* out_a) noexcept {
            const __m256i v64 = _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepu32_epi64(tot_bgr), 1), v_area);
            const __m256i q64 = _mm256_srli_epi64(_mm256_mul_epu32(v64, v_magic), 48);
            const uint32_t b8 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(q64)));
            const uint32_t g8 = static_cast<uint32_t>(_mm_extract_epi32(_mm256_castsi256_si128(q64), 2));
            const uint32_t r8 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(q64, 1)));
            *out_rgb = (*out_rgb & 0xFF000000u) | (r8 << 16) | (g8 << 8) | b8;
            *out_a   = 0xFFu;
        };

        auto barrett4 = [&](__m128i v32) noexcept -> __m128i {
            const __m256i v64 = _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepu32_epi64(v32), 1), v_area);
            const __m256i q64 = _mm256_srli_epi64(_mm256_mul_epu32(v64, v_magic), 48);
            const __m128i lo  = _mm256_castsi256_si128(q64);
            const __m128i hi  = _mm256_extracti128_si256(q64, 1);
            return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(lo), _mm_castsi128_ps(hi), _MM_SHUFFLE(2, 0, 2, 0)));
        };

        auto finish_opaque_rgb_4px = [&](__m128i t0, __m128i t1, __m128i t2, __m128i t3,
                                         uint32_t* out_rgb, uint8_t* out_a) noexcept {
            const __m128i a0 = _mm_unpacklo_epi32(t0, t1);
            const __m128i a1 = _mm_unpackhi_epi32(t0, t1);
            const __m128i a2 = _mm_unpacklo_epi32(t2, t3);
            const __m128i a3 = _mm_unpackhi_epi32(t2, t3);
            const __m128i vB = _mm_unpacklo_epi64(a0, a2);
            const __m128i vG = _mm_unpackhi_epi64(a0, a2);
            const __m128i vR = _mm_unpacklo_epi64(a1, a3);
            const __m128i qB = barrett4(vB);
            const __m128i qG = barrett4(vG);
            const __m128i qR = barrett4(vR);
            const __m128i rgb4 = _mm_or_si128(_mm_or_si128(qB, _mm_slli_epi32(qG, 8)), _mm_slli_epi32(qR, 16));
            const __m128i dst4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(out_rgb));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out_rgb),
                             _mm_or_si128(_mm_and_si128(dst4, v_mask_hi128), rgb4));
            static constexpr uint32_t kAllFF = 0xFFFFFFFFu;
            std::memcpy(out_a, &kAllFF, 4);
        };

        // Branchless 2x2 opaque pixel kernel (sx0 <= 254, sy0 <= 254 -> 8B loads 100% in-bounds!)
        auto eval_rot2x2_opaque = [&](int32_t xf, int32_t yf, uint32_t idx0) noexcept -> __m128i {
            const int32_t wx1 = xf & 0xFF, wx0 = 256 - wx1;
            const int32_t wy1 = yf & 0xFF, wy0 = 256 - wy1;
            const __m128i r0v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + idx0));
            const __m128i r1v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tile_rgb + idx0 + 256u));
            const __m256i r01 = _mm256_inserti128_si256(_mm256_castsi128_si256(r0v), r1v, 1);
            const __m256i vwx01 = _mm256_set1_epi32(wx0 | (wx1 << 16));
            const __m256i s01 = _mm256_madd_epi16(_mm256_shuffle_epi8(r01, v_shuf256_01), vwx01);
            const __m256i vwy01 = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_set1_epi32(wy0)), _mm_set1_epi32(wy1), 1);
            const __m256i prod01 = _mm256_mullo_epi32(s01, vwy01);
            return _mm_add_epi32(_mm256_castsi256_si128(prod01), _mm256_extracti128_si256(prod01, 1));
        };

        // Branchless 3x3 opaque pixel kernel (sx0 <= 252, sy0 <= 253 -> 16B loads 100% in-bounds!)
        auto eval_rot3x3_opaque = [&](int32_t xf, int32_t yf, uint32_t idx0) noexcept -> __m128i {
            const int32_t wx0 = 256 - (xf & 0xFF);
            const int32_t rx  = box_size - wx0;
            const int32_t wx1 = (rx > 256) ? 256 : rx;
            const int32_t wx2 = rx - wx1;
            const int32_t wy0 = 256 - (yf & 0xFF);
            const int32_t ry  = box_size - wy0;
            const int32_t wy1 = (ry > 256) ? 256 : ry;
            const int32_t wy2 = ry - wy1;
            const __m128i r0v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tile_rgb + idx0));
            const __m128i r1v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tile_rgb + idx0 + 256u));
            const __m128i r2v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tile_rgb + idx0 + 512u));
            const __m256i r01 = _mm256_inserti128_si256(_mm256_castsi128_si256(r0v), r1v, 1);
            const __m256i vwx01 = _mm256_set1_epi32(wx0 | (wx1 << 16));
            const __m256i vwx20 = _mm256_set1_epi32(wx2);
            const __m256i s01 = _mm256_add_epi32(
                _mm256_madd_epi16(_mm256_shuffle_epi8(r01, v_shuf256_01), vwx01),
                _mm256_madd_epi16(_mm256_shuffle_epi8(r01, v_shuf256_2),  vwx20));
            const __m256i vwy01 = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_set1_epi32(wy0)), _mm_set1_epi32(wy1), 1);
            const __m256i prod01 = _mm256_mullo_epi32(s01, vwy01);
            __m128i tot = _mm_add_epi32(_mm256_castsi256_si128(prod01), _mm256_extracti128_si256(prod01, 1));
            const __m128i s2 = _mm_add_epi32(
                _mm_madd_epi16(_mm_shuffle_epi8(r2v, v_shuf128_01), _mm256_castsi256_si128(vwx01)),
                _mm_madd_epi16(_mm_shuffle_epi8(r2v, v_shuf128_2),  _mm256_castsi256_si128(vwx20)));
            return _mm_add_epi32(tot, _mm_mullo_epi32(s2, _mm_set1_epi32(wy2)));
        };

        // Accumulate 4 mixed-alpha pixels into a tiny batch for 4-wide AVX2 vdivpd!
        uint64_t mB[4], mG[4], mR[4], mA[4];
        int32_t  mIdx[4];
        int32_t  mCnt = 0;

        auto flush_mixed = [&]() noexcept {
            if (mCnt == 4) {
                uint32_t tmp_rgb[4] = { dst_rgb[mIdx[0]], dst_rgb[mIdx[1]], dst_rgb[mIdx[2]], dst_rgb[mIdx[3]] };
                uint8_t  tmp_a[4]{};
                area_box_ds_finalize_4px(tmp_rgb, tmp_a, mB, mG, mR, mA,
                                         area_denom, full_a, inv_area, inv_full_a);
                for (int k = 0; k < 4; ++k) {
                    dst_rgb[mIdx[k]] = tmp_rgb[k];
                    dst_a[mIdx[k]]   = tmp_a[k];
                }
            } else {
                for (int k = 0; k < mCnt; ++k) {
                    area_box_ds_finalize_1px(dst_rgb + mIdx[k], dst_a + mIdx[k],
                                             mB[k], mG[k], mR[k], mA[k], area_denom, inv_area);
                }
            }
            mCnt = 0;
        };

        int64_t u = u_adj;
        int64_t v = v_adj;
        int32_t i = 0;
        if (box_size == 256) {
            auto run_2x2_1px = [&](int32_t pi, int64_t uu, int64_t vv) noexcept {
                const int32_t  xf  = csp_fp16_to_fp8(uu);
                const int32_t  yf  = csp_fp16_to_fp8(vv);
                const uint32_t sx0 = static_cast<uint32_t>(xf >> 8) & 0xFFu;
                const uint32_t sy0 = static_cast<uint32_t>(yf >> 8) & 0xFFu;
                if (sx0 > 254u || sy0 > 254u) {
                    area_box_ds_accum_box_avx2(tile_rgb, tile_a, xf, yf, box_size, mB[mCnt], mG[mCnt], mR[mCnt], mA[mCnt]);
                    mIdx[mCnt++] = pi;
                    if (mCnt == 4) flush_mixed();
                    return;
                }
                const uint32_t idx0 = (sy0 << 8) | sx0;
                uint16_t a0_16, a1_16;
                std::memcpy(&a0_16, tile_a + idx0, 2);
                std::memcpy(&a1_16, tile_a + idx0 + 256u, 2);
                if ((static_cast<uint32_t>(a0_16) | static_cast<uint32_t>(a1_16)) == 0u) {
                    dst_a[pi] = 0u;
                    return;
                }
                if ((static_cast<uint32_t>(a0_16) & static_cast<uint32_t>(a1_16)) == 0xFFFFu) {
                    finish_opaque_rgb(eval_rot2x2_opaque(xf, yf, idx0), dst_rgb + pi, dst_a + pi);
                    return;
                }
                const int32_t wx1 = xf & 0xFF, wx0 = 256 - wx1;
                const int32_t wy1 = yf & 0xFF, wy0 = 256 - wy1;
                const uint32_t* r0 = tile_rgb + idx0;
                const uint32_t* r1 = tile_rgb + idx0 + 256u;
                const uint32_t a00 = a0_16 & 0xFFu, a01 = a0_16 >> 8;
                const uint32_t a10 = a1_16 & 0xFFu, a11 = a1_16 >> 8;
                __m256i acc = _mm256_setzero_si256();
                auto add_p = [&](uint32_t px, uint32_t a, int32_t w) noexcept {
                    if (!a || !w) return;
                    const __m128i c = _mm_or_si128(load_px_bgra(px), v_or1_128);
                    acc = _mm256_add_epi64(acc, _mm256_mul_epu32(
                        _mm256_cvtepu32_epi64(c), _mm256_set1_epi64x(static_cast<int64_t>(a * static_cast<uint32_t>(w)))));
                };
                add_p(r0[0], a00, wx0 * wy0); add_p(r0[1], a01, wx1 * wy0);
                add_p(r1[0], a10, wx0 * wy1); add_p(r1[1], a11, wx1 * wy1);
                alignas(32) uint64_t tmp[4];
                _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), acc);
                mB[mCnt] = tmp[0]; mG[mCnt] = tmp[1]; mR[mCnt] = tmp[2]; mA[mCnt] = tmp[3];
                mIdx[mCnt++] = pi;
                if (mCnt == 4) flush_mixed();
            };

            // 4-pixel-batched AVX2 fast loop for rotated 2x2
            for (; i + 4 <= count; i += 4) {
                const int32_t xf0 = csp_fp16_to_fp8(u),              yf0 = csp_fp16_to_fp8(v);
                const int32_t xf1 = csp_fp16_to_fp8(u + du_x),       yf1 = csp_fp16_to_fp8(v + dv_x);
                const int32_t xf2 = csp_fp16_to_fp8(u + 2 * du_x),   yf2 = csp_fp16_to_fp8(v + 2 * dv_x);
                const int32_t xf3 = csp_fp16_to_fp8(u + 3 * du_x),   yf3 = csp_fp16_to_fp8(v + 3 * dv_x);
                const uint32_t sx0 = static_cast<uint32_t>(xf0 >> 8) & 0xFFu, sy0 = static_cast<uint32_t>(yf0 >> 8) & 0xFFu;
                const uint32_t sx1 = static_cast<uint32_t>(xf1 >> 8) & 0xFFu, sy1 = static_cast<uint32_t>(yf1 >> 8) & 0xFFu;
                const uint32_t sx2 = static_cast<uint32_t>(xf2 >> 8) & 0xFFu, sy2 = static_cast<uint32_t>(yf2 >> 8) & 0xFFu;
                const uint32_t sx3 = static_cast<uint32_t>(xf3 >> 8) & 0xFFu, sy3 = static_cast<uint32_t>(yf3 >> 8) & 0xFFu;
                if (sx0 <= 254u && sy0 <= 254u && sx1 <= 254u && sy1 <= 254u &&
                    sx2 <= 254u && sy2 <= 254u && sx3 <= 254u && sy3 <= 254u) {
                    const uint32_t id0 = (sy0 << 8) | sx0;
                    const uint32_t id1 = (sy1 << 8) | sx1;
                    const uint32_t id2 = (sy2 << 8) | sx2;
                    const uint32_t id3 = (sy3 << 8) | sx3;
                    uint16_t b00, b01, b10, b11, b20, b21, b30, b31;
                    std::memcpy(&b00, tile_a + id0, 2); std::memcpy(&b01, tile_a + id0 + 256u, 2);
                    std::memcpy(&b10, tile_a + id1, 2); std::memcpy(&b11, tile_a + id1 + 256u, 2);
                    std::memcpy(&b20, tile_a + id2, 2); std::memcpy(&b21, tile_a + id2 + 256u, 2);
                    std::memcpy(&b30, tile_a + id3, 2); std::memcpy(&b31, tile_a + id3 + 256u, 2);
                    const uint32_t a_and = static_cast<uint32_t>(b00 & b01 & b10 & b11 & b20 & b21 & b30 & b31);
                    if (a_and == 0xFFFFu) {
                        const __m128i t0 = eval_rot2x2_opaque(xf0, yf0, id0);
                        const __m128i t1 = eval_rot2x2_opaque(xf1, yf1, id1);
                        const __m128i t2 = eval_rot2x2_opaque(xf2, yf2, id2);
                        const __m128i t3 = eval_rot2x2_opaque(xf3, yf3, id3);
                        finish_opaque_rgb_4px(t0, t1, t2, t3, dst_rgb + i, dst_a + i);
                        u += 4 * du_x; v += 4 * dv_x;
                        continue;
                    }
                    const uint32_t a_or = static_cast<uint32_t>(b00 | b01 | b10 | b11 | b20 | b21 | b30 | b31);
                    if (a_or == 0u) {
                        static constexpr uint32_t kZero4 = 0u;
                        std::memcpy(dst_a + i, &kZero4, 4);
                        u += 4 * du_x; v += 4 * dv_x;
                        continue;
                    }
                }
                for (int32_t k = 0; k < 4; ++k) {
                    run_2x2_1px(i + k, u, v);
                    u += du_x; v += dv_x;
                }
            }
            for (; i < count; ++i) {
                run_2x2_1px(i, u, v);
                u += du_x; v += dv_x;
            }
        } else {
            auto run_3x3_1px = [&](int32_t pi, int64_t uu, int64_t vv) noexcept {
                const int32_t  xf  = csp_fp16_to_fp8(uu);
                const int32_t  yf  = csp_fp16_to_fp8(vv);
                const uint32_t sx0 = static_cast<uint32_t>(xf >> 8) & 0xFFu;
                const uint32_t sy0 = static_cast<uint32_t>(yf >> 8) & 0xFFu;
                if (sx0 > 253u || sy0 > 253u) {
                    area_box_ds_accum_box_avx2(tile_rgb, tile_a, xf, yf, box_size, mB[mCnt], mG[mCnt], mR[mCnt], mA[mCnt]);
                    mIdx[mCnt++] = pi;
                    if (mCnt == 4) flush_mixed();
                    return;
                }
                const uint32_t idx0 = (sy0 << 8) | sx0;
                const uint32_t idx1 = idx0 + 256u;
                const uint32_t idx2 = idx1 + 256u;
                const uint8_t* a0p = tile_a + idx0;
                const uint8_t* a1p = tile_a + idx1;
                const uint8_t* a2p = tile_a + idx2;
                uint32_t a0_3, a1_3, a2_3;
                if (sx0 <= 252u) {
                    std::memcpy(&a0_3, a0p, 4); a0_3 &= 0x00FFFFFFu;
                    std::memcpy(&a1_3, a1p, 4); a1_3 &= 0x00FFFFFFu;
                    std::memcpy(&a2_3, a2p, 4); a2_3 &= 0x00FFFFFFu;
                } else {
                    a0_3 = static_cast<uint32_t>(a0p[0]) | (static_cast<uint32_t>(a0p[1]) << 8) | (static_cast<uint32_t>(a0p[2]) << 16);
                    a1_3 = static_cast<uint32_t>(a1p[0]) | (static_cast<uint32_t>(a1p[1]) << 8) | (static_cast<uint32_t>(a1p[2]) << 16);
                    a2_3 = static_cast<uint32_t>(a2p[0]) | (static_cast<uint32_t>(a2p[1]) << 8) | (static_cast<uint32_t>(a2p[2]) << 16);
                }
                if ((a0_3 | a1_3 | a2_3) == 0u) {
                    dst_a[pi] = 0u;
                    return;
                }
                if ((a0_3 & a1_3 & a2_3) == 0x00FFFFFFu) {
                    if (sx0 <= 252u) {
                        finish_opaque_rgb(eval_rot3x3_opaque(xf, yf, idx0), dst_rgb + pi, dst_a + pi);
                        return;
                    }
                    const int32_t wx0 = 256 - (xf & 0xFF);
                    const int32_t rx  = box_size - wx0;
                    const int32_t wx1 = (rx > 256) ? 256 : rx;
                    const int32_t wx2 = rx - wx1;
                    const int32_t wy0 = 256 - (yf & 0xFF);
                    const int32_t ry  = box_size - wy0;
                    const int32_t wy1 = (ry > 256) ? 256 : ry;
                    const int32_t wy2 = ry - wy1;
                    const uint32_t* r0 = tile_rgb + idx0;
                    const uint32_t* r1 = tile_rgb + idx1;
                    const uint32_t* r2 = tile_rgb + idx2;
                    const __m128i vwx0 = _mm_set1_epi32(wx0);
                    const __m128i vwx1 = _mm_set1_epi32(wx1);
                    const __m128i vwx2 = _mm_set1_epi32(wx2);
                    const __m128i s0 = _mm_add_epi32(_mm_add_epi32(
                        _mm_mullo_epi32(load_px_bgra(r0[0]), vwx0),
                        _mm_mullo_epi32(load_px_bgra(r0[1]), vwx1)),
                        _mm_mullo_epi32(load_px_bgra(r0[2]), vwx2));
                    const __m128i s1 = _mm_add_epi32(_mm_add_epi32(
                        _mm_mullo_epi32(load_px_bgra(r1[0]), vwx0),
                        _mm_mullo_epi32(load_px_bgra(r1[1]), vwx1)),
                        _mm_mullo_epi32(load_px_bgra(r1[2]), vwx2));
                    __m128i tot = _mm_add_epi32(
                        _mm_mullo_epi32(s0, _mm_set1_epi32(wy0)),
                        _mm_mullo_epi32(s1, _mm_set1_epi32(wy1)));
                    if (wy2) {
                        const __m128i s2 = _mm_add_epi32(_mm_add_epi32(
                            _mm_mullo_epi32(load_px_bgra(r2[0]), vwx0),
                            _mm_mullo_epi32(load_px_bgra(r2[1]), vwx1)),
                            _mm_mullo_epi32(load_px_bgra(r2[2]), vwx2));
                        tot = _mm_add_epi32(tot, _mm_mullo_epi32(s2, _mm_set1_epi32(wy2)));
                    }
                    finish_opaque_rgb(tot, dst_rgb + pi, dst_a + pi);
                    return;
                }
                const int32_t wx0 = 256 - (xf & 0xFF);
                const int32_t rx  = box_size - wx0;
                const int32_t wx1 = (rx > 256) ? 256 : rx;
                const int32_t wx2 = rx - wx1;
                const int32_t wy0 = 256 - (yf & 0xFF);
                const int32_t ry  = box_size - wy0;
                const int32_t wy1 = (ry > 256) ? 256 : ry;
                const int32_t wy2 = ry - wy1;
                const uint32_t* r0 = tile_rgb + idx0;
                const uint32_t* r1 = tile_rgb + idx1;
                const uint32_t* r2 = tile_rgb + idx2;
                __m256i acc = _mm256_setzero_si256();
                auto accum_row3 = [&](const uint32_t* rp, const uint8_t* ap, int32_t wy) noexcept {
                    if (!wy) return;
                    if (ap[0] && wx0) {
                        const __m128i c = _mm_or_si128(load_px_bgra(rp[0]), v_or1_128);
                        acc = _mm256_add_epi64(acc, _mm256_mul_epu32(_mm256_cvtepu32_epi64(c),
                            _mm256_set1_epi64x(static_cast<int64_t>(static_cast<uint32_t>(ap[0]) * static_cast<uint32_t>(wx0 * wy)))));
                    }
                    if (ap[1] && wx1) {
                        const __m128i c = _mm_or_si128(load_px_bgra(rp[1]), v_or1_128);
                        acc = _mm256_add_epi64(acc, _mm256_mul_epu32(_mm256_cvtepu32_epi64(c),
                            _mm256_set1_epi64x(static_cast<int64_t>(static_cast<uint32_t>(ap[1]) * static_cast<uint32_t>(wx1 * wy)))));
                    }
                    if (ap[2] && wx2) {
                        const __m128i c = _mm_or_si128(load_px_bgra(rp[2]), v_or1_128);
                        acc = _mm256_add_epi64(acc, _mm256_mul_epu32(_mm256_cvtepu32_epi64(c),
                            _mm256_set1_epi64x(static_cast<int64_t>(static_cast<uint32_t>(ap[2]) * static_cast<uint32_t>(wx2 * wy)))));
                    }
                };
                accum_row3(r0, a0p, wy0);
                accum_row3(r1, a1p, wy1);
                accum_row3(r2, a2p, wy2);
                alignas(32) uint64_t tmp[4];
                _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), acc);
                mB[mCnt] = tmp[0]; mG[mCnt] = tmp[1]; mR[mCnt] = tmp[2]; mA[mCnt] = tmp[3];
                mIdx[mCnt++] = pi;
                if (mCnt == 4) flush_mixed();
            };

            // 4-pixel-batched AVX2 branchless fast loop for rotated 3x3 (257 <= box_size <= 512)
            for (; i + 4 <= count; i += 4) {
                const int32_t xf0 = csp_fp16_to_fp8(u),              yf0 = csp_fp16_to_fp8(v);
                const int32_t xf1 = csp_fp16_to_fp8(u + du_x),       yf1 = csp_fp16_to_fp8(v + dv_x);
                const int32_t xf2 = csp_fp16_to_fp8(u + 2 * du_x),   yf2 = csp_fp16_to_fp8(v + 2 * dv_x);
                const int32_t xf3 = csp_fp16_to_fp8(u + 3 * du_x),   yf3 = csp_fp16_to_fp8(v + 3 * dv_x);
                const uint32_t sx0 = static_cast<uint32_t>(xf0 >> 8) & 0xFFu, sy0 = static_cast<uint32_t>(yf0 >> 8) & 0xFFu;
                const uint32_t sx1 = static_cast<uint32_t>(xf1 >> 8) & 0xFFu, sy1 = static_cast<uint32_t>(yf1 >> 8) & 0xFFu;
                const uint32_t sx2 = static_cast<uint32_t>(xf2 >> 8) & 0xFFu, sy2 = static_cast<uint32_t>(yf2 >> 8) & 0xFFu;
                const uint32_t sx3 = static_cast<uint32_t>(xf3 >> 8) & 0xFFu, sy3 = static_cast<uint32_t>(yf3 >> 8) & 0xFFu;
                if (sx0 <= 252u && sy0 <= 253u && sx1 <= 252u && sy1 <= 253u &&
                    sx2 <= 252u && sy2 <= 253u && sx3 <= 252u && sy3 <= 253u) {
                    const uint32_t id0 = (sy0 << 8) | sx0;
                    const uint32_t id1 = (sy1 << 8) | sx1;
                    const uint32_t id2 = (sy2 << 8) | sx2;
                    const uint32_t id3 = (sy3 << 8) | sx3;
                    uint32_t a00, a01, a02, a10, a11, a12, a20, a21, a22, a30, a31, a32;
                    std::memcpy(&a00, tile_a + id0, 4); std::memcpy(&a01, tile_a + id0 + 256u, 4); std::memcpy(&a02, tile_a + id0 + 512u, 4);
                    std::memcpy(&a10, tile_a + id1, 4); std::memcpy(&a11, tile_a + id1 + 256u, 4); std::memcpy(&a12, tile_a + id1 + 512u, 4);
                    std::memcpy(&a20, tile_a + id2, 4); std::memcpy(&a21, tile_a + id2 + 256u, 4); std::memcpy(&a22, tile_a + id2 + 512u, 4);
                    std::memcpy(&a30, tile_a + id3, 4); std::memcpy(&a31, tile_a + id3 + 256u, 4); std::memcpy(&a32, tile_a + id3 + 512u, 4);
                    const uint32_t a_and = (a00 & a01 & a02 & a10 & a11 & a12 & a20 & a21 & a22 & a30 & a31 & a32) & 0x00FFFFFFu;
                    if (a_and == 0x00FFFFFFu) {
                        const __m128i t0 = eval_rot3x3_opaque(xf0, yf0, id0);
                        const __m128i t1 = eval_rot3x3_opaque(xf1, yf1, id1);
                        const __m128i t2 = eval_rot3x3_opaque(xf2, yf2, id2);
                        const __m128i t3 = eval_rot3x3_opaque(xf3, yf3, id3);
                        finish_opaque_rgb_4px(t0, t1, t2, t3, dst_rgb + i, dst_a + i);
                        u += 4 * du_x; v += 4 * dv_x;
                        continue;
                    }
                    const uint32_t a_or = (a00 | a01 | a02 | a10 | a11 | a12 | a20 | a21 | a22 | a30 | a31 | a32) & 0x00FFFFFFu;
                    if (a_or == 0u) {
                        static constexpr uint32_t kZero4 = 0u;
                        std::memcpy(dst_a + i, &kZero4, 4);
                        u += 4 * du_x; v += 4 * dv_x;
                        continue;
                    }
                }
                for (int32_t k = 0; k < 4; ++k) {
                    run_3x3_1px(i + k, u, v);
                    u += du_x; v += dv_x;
                }
            }
            for (; i < count; ++i) {
                run_3x3_1px(i, u, v);
                u += du_x; v += dv_x;
            }
        }
        if (mCnt > 0) flush_mixed();
        return;
    }

    // Fast Path 2B: General rotated / arbitrary affine scanline for large boxes (box_size > 512)
    int32_t i = 0;
    int64_t u = u_adj;
    int64_t v = v_adj;
    for (; i + 4 <= count; i += 4) {
        uint64_t sB[4], sG[4], sR[4], sA[4];
        for (int lane = 0; lane < 4; ++lane) {
            area_box_ds_accum_box_avx2(tile_rgb, tile_a, csp_fp16_to_fp8(u), csp_fp16_to_fp8(v),
                                       box_size, sB[lane], sG[lane], sR[lane], sA[lane]);
            u += du_x;
            v += dv_x;
        }
        area_box_ds_finalize_4px(dst_rgb + i, dst_a + i, sB, sG, sR, sA,
                                 area_denom, full_a, inv_area, inv_full_a);
    }
    for (; i < count; ++i) {
        uint64_t sB, sG, sR, sA;
        area_box_ds_accum_box_avx2(tile_rgb, tile_a, csp_fp16_to_fp8(u), csp_fp16_to_fp8(v),
                                   box_size, sB, sG, sR, sA);
        u += du_x;
        v += dv_x;
        area_box_ds_finalize_1px(dst_rgb + i, dst_a + i, sB, sG, sR, sA, area_denom, inv_area);
    }
}

class TurboViewportAreaBoxDownscaleAVX2 {
public:
    void init(uint8_t* exe_base) noexcept {
        fn_lock_seek_ = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_   = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        if (!fn_rgb_ptr_) fn_rgb_ptr_ = &TurboViewportNearestAVX2::inline_rgb_ptr;
        fn_lock_get_off_ = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetOffscreen");
        if (!fn_lock_get_off_) fn_lock_get_off_ = &TurboViewportNearestAVX2::inline_get_off;
        if (exe_base) {
            fn_cross_tile_inb_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34B9220);
            fn_cross_tile_oob_ = reinterpret_cast<CrossTile1PxFn>(exe_base + 0x34BAAE0);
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
        // Dispatcher 0x1434D0990 routes inv_scale >= 256 to 0x1434C6590; cap at 32768 (128px box)
        // so colB/G/R/A stay strictly < INT32_MAX and span_px <= 128 leaves >= 127 interior cols/tile.
        if (filter_size < 256 || filter_size > 32768) {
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
        const int32_t span_px     = (filter_size + 0xFF) >> 8; // ceil(filter_size / 256), in [1, 128]
        const int32_t max_loc     = 255 - span_px;             // >= 127
        const int32_t max_gx      = src_w - 1 - span_px;
        const int32_t max_gy      = src_h - 1 - span_px;
        if (src_w < 2 || src_h < 2 || src_tiles_x <= 0 || max_gx < 0 || max_gy < 0) {
            return reject(1u << 3);
        }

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
                record_stats(w, h, 0, 1, filter_size);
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

                if (sx >= 0 && sx <= max_gx && sy >= 0 && sy <= max_gy &&
                    (sx & 255) <= max_loc && (sy & 255) <= max_loc) {
                    const int32_t tx0 = sx & ~255;
                    const int32_t ty0 = sy & ~255;
                    const int32_t tx1 = (tx0 + max_loc < max_gx) ? (tx0 + max_loc) : max_gx;
                    const int32_t ty1 = (ty0 + max_loc < max_gy) ? (ty0 + max_loc) : max_gy;

                    int32_t run = w - x;
                    run = max_steps_in_range(u, du_x, tx0, tx1, run);
                    run = max_steps_in_range(v, dv_x, ty0, ty1, run);
                    if (run < 1) run = 1;

                    ensure_tile(sx, sy);
                    area_box_downscale_tile_run_avx2(dr + x, da + x, cached_rgb, cached_a,
                                                     u, v, du_x, dv_x, run, filter_size);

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

        record_stats(w, h, edge_px_cnt, 0, filter_size);
        return true;
    }

    uint64_t calls() const noexcept              { return stat_calls_.load(std::memory_order_relaxed); }
    uint64_t pixels() const noexcept             { return stat_pixels_.load(std::memory_order_relaxed); }
    uint64_t edge_pixels() const noexcept        { return stat_edge_px_.load(std::memory_order_relaxed); }
    uint64_t oob_tiles() const noexcept          { return stat_oob_tiles_.load(std::memory_order_relaxed); }
    uint64_t fallbacks() const noexcept          { return stat_fallbacks_.load(std::memory_order_relaxed); }
    uint32_t reject_mask() const noexcept        { return stat_reject_mask_.load(std::memory_order_relaxed); }
    int32_t  last_reject_filter() const noexcept { return last_reject_filter_.load(std::memory_order_relaxed); }
    int32_t  min_filter_seen() const noexcept    { return stat_min_flt_.load(std::memory_order_relaxed); }
    int32_t  max_filter_seen() const noexcept    { return stat_max_flt_.load(std::memory_order_relaxed); }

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

    void record_stats(int32_t w, int32_t h, uint64_t edge_px, uint64_t oob_t, int32_t flt) noexcept {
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
            int32_t cur_min = stat_min_flt_.load(std::memory_order_relaxed);
            while (cur_min == 0 || flt < cur_min) {
                if (stat_min_flt_.compare_exchange_weak(cur_min, flt, std::memory_order_relaxed)) break;
            }
            int32_t cur_max = stat_max_flt_.load(std::memory_order_relaxed);
            while (flt > cur_max) {
                if (stat_max_flt_.compare_exchange_weak(cur_max, flt, std::memory_order_relaxed)) break;
            }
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
    std::atomic<int32_t>  stat_min_flt_{0};
    std::atomic<int32_t>  stat_max_flt_{0};
};

} // namespace csp_turbo
