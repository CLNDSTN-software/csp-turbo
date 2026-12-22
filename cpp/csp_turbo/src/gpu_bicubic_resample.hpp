#pragma once

// ============================================================================
// ENGINE 81c (v1.0.1, Experimental): Persistent-VRAM D3D11 Compute Offload
// for PWOffscreen::ResampleRect (exp_gpu_bicubic_resample)
//
// Architecture (synthesized from Phase A/B measurements on 4K keyframed animation):
//   1. Persistent VRAM Tile Pool (`Texture2DArray<R32_UINT>`, [256 x 256 x N]):
//      - Packs CSP 8-bit source tiles (4/4/3 BGRX+A, 3/3/3 BGR+A, or alpha-only)
//        into 32-bit BGRA (`B | G<<8 | R<<16 | A<<24`), cutting VRAM and PCIe
//        traffic by 20% and enabling 1-fetch 2D hardware texture-cache reads.
//      - Batched 16-tile staging upload (`256 x 4096` staging Texture2D) uploads
//        each unmodified 4K layer ONCE, achieving ~99% VRAM cache hit rate across
//        animation frames, playback scrubs, and interactive transforms.
//   2. Linearizable O(1) Write Invalidation (`GpuTileEpochTable`):
//      - Lock-free atomic bucket table bumped unconditionally on every
//        `TileEntry::UnlockWrite` BEFORE CSP releases `[te+0x28]`.
//      - Validated alongside `(te, raw, tb_ptr, tb_ctrl, format_sig)` so brush
//        edits, filters, undo/redo COW swaps, clears, and pointer reuse NEVER
//        read stale VRAM pixels.
//   3. Pure-INT32 SM5.0 HLSL Compute Shader (`cs_5_0`, zero FP64):
//      - Uses the exact `bicubic_weights_lut()` integer Keys (`a = -1.0`) LUT
//        and split-int32 + exact 64-bit residual quotient correction for
//        100.000% bit-exact parity with 64-bit integer CPU / Stock CSP.
//      - Per-256px-tile origin `fp64` table in `cbuffer` eliminates 1-ULP drift
//        across multi-tile dispatches.
//   4. Adaptive 32-Slot Decoded Layer Prefetch Ring (`<= 96 MB` host RAM):
//      - CSP composites tile-by-tile (~12 calls/layer/frame with identical
//        `(src_off, dst_bounds_d)`). On the first tile miss, Engine 81c renders
//        the whole transformed layer (up to 1 MPx, e.g. 960x540) in 1 GPU
//        dispatch (~200-280 us), serving the remaining ~11 tiles via fast AVX2
//        unpack (~10 us) with ZERO extra GPU syncs (works for both tile-major
//        and layer-major compositing!).
//   5. Safe Fallback & Stock Mode:
//      - Zero impact on startup (lazy D3D11 init on first eligible call).
//      - Cleanly falls back to CPU Engine 81b on unsupported formats (e.g.
//        4-ch CMYK+A), small unbatched rects, device lost, or VRAM pressure.
//      - Every new device first draws a known tile and must match the CPU engine
//        bit for bit (run_self_test_locked); a software renderer is never used.
//      - `reset_caches()` / `shutdown()` immediately frees all VRAM and RAM on
//        Stock Mode toggle or hot-reload teardown.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <d3dcompiler.h>
#include <immintrin.h>

#include "gpu_health.hpp"
#include "gpu_vram_exempt.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace csp_turbo {

// Forward declaration from file_load_turbo.hpp (single source of truth for exact Keys a=-1.0 LUT)
struct BicubicWeightsRow;
inline const BicubicWeightsRow* bicubic_weights_lut() noexcept;
// Forward declaration from file_load_turbo.hpp: what CPU Engine 81b draws for a request over one source tile.
struct GpuBicubicResampleRequest;
inline void bicubic_cpu_reference_bgra32(const GpuBicubicResampleRequest& req, const uint8_t* raw_tile, uint32_t* out_bgra);

// ============================================================================
// Pure-INT32 SM5.0 HLSL Compute Shader (zero FP64, 100.000% bit-exact Keys a=-1.0)
// ============================================================================
inline const char* gpu_bicubic_hlsl_source() noexcept {
    return R"HLSL(
cbuffer Params : register(b0) {
    int   dst_x0;
    int   dst_y0;
    int   dst_w;
    int   dst_h;

    int   tx0;
    int   ty0;
    int   gw;
    int   gh;

    int   lock_x0;
    int   lock_y0;
    int   lock_x1;
    int   lock_y1;

    int   sx0;
    int   sy0;
    int   sx1_m1;
    int   sy1_m1;

    int   vs_x0;
    int   vs_y0;
    int   vs_x1;
    int   vs_y1;

    uint  flags;      // bit0=clip_en, bits8..15=def_a
    int   dst_tx0;    // dst_x0 >> 8
    int   dst_ty0;    // dst_y0 >> 8
    int   _pad0;

    uint  step_x_lo;
    int   step_x_hi;
    uint  step_y_lo;
    int   step_y_hi;

    // Exact per-256px-tile origin parameters (eliminates 1-ULP drift across tile boundaries!)
    // Each entry: (origin_px, fp0_lo, fp0_hi, 0) packed in uint4 (up to 8 tiles in X and 8 in Y = 2048x2048).
    uint4 col_tiles[8];
    uint4 row_tiles[8];
};

Texture2DArray<uint>     g_tile_pool  : register(t0); // [256 x 256 x N], R32_UINT packed BGRA
Buffer<int>              g_grid_slots : register(t1);
Buffer<int4>             g_keys_lut   : register(t2);
RWStructuredBuffer<uint> g_out_bgra   : register(u0);

void umul32(uint a, uint b, out uint hi, out uint lo) {
    uint al = a & 0xFFFFu, ah = a >> 16;
    uint bl = b & 0xFFFFu, bh = b >> 16;
    uint p0 = al * bl, p1 = al * bh, p2 = ah * bl, p3 = ah * bh;
    uint mid = (p0 >> 16) + (p1 & 0xFFFFu) + (p2 & 0xFFFFu);
    lo = (p0 & 0xFFFFu) | (mid << 16);
    hi = p3 + (p1 >> 16) + (p2 >> 16) + (mid >> 16);
}

void fp64_advance(uint base_lo, int base_hi, uint step_lo, int step_hi, uint k, out int out_ix, out uint out_fx) {
    uint p_hi, p_lo;
    umul32(step_lo, k, p_hi, p_lo);
    uint sum_lo = base_lo + p_lo;
    uint sum_hi = asuint(base_hi) + p_hi + asuint(step_hi) * k + (sum_lo < base_lo ? 1u : 0u);
    out_ix = asint(sum_hi);
    out_fx = (sum_lo >> 24) & 0xFFu;
}

uint fetch_px(int sx, int sy, uint def_px) {
    if (sx < lock_x0 || sx >= lock_x1 || sy < lock_y0 || sy >= lock_y1) return def_px;
    int gx = (sx >> 8) - tx0;
    int gy = (sy >> 8) - ty0;
    if ((uint)gx >= (uint)gw || (uint)gy >= (uint)gh) return def_px;
    int slot = g_grid_slots[gy * gw + gx];
    if (slot < 0) return def_px;
    return g_tile_pool.Load(int4(sx & 255, sy & 255, slot, 0));
}

int mul_shr16(int wy, int wx) {
    int wy_h = wy >> 8;
    int wy_l = wy & 255;
    int p_h  = wy_h * wx;
    int p_l  = wy_l * wx;
    return (p_h + (p_l >> 8)) >> 8;
}

uint exact_div_clamp_u8(int sum_hi, int sum_lo, int den) {
    int l_tot = sum_lo + (den >> 1);
    int h_tot = sum_hi + (l_tot >> 8);
    int l_rem = l_tot & 255;
    if (h_tot < 0 || (h_tot == 0 && l_rem == 0)) return 0u;
    int q = clamp(int((float(h_tot) * 256.0 + float(l_rem)) / float(den)), 0, 256);
    uint num_hi = uint(h_tot) >> 24;
    uint num_lo = (uint(h_tot) << 8) | uint(l_rem);
    [unroll]
    for (int iter = 0; iter < 2; ++iter) {
        uint qd_hi, qd_lo;
        umul32(uint(q), uint(den), qd_hi, qd_lo);
        if (qd_hi > num_hi || (qd_hi == num_hi && qd_lo > num_lo)) {
            q -= 1;
        } else {
            uint q1_lo = qd_lo + uint(den);
            uint q1_hi = qd_hi + (q1_lo < qd_lo ? 1u : 0u);
            if (q1_hi < num_hi || (q1_hi == num_hi && q1_lo <= num_lo)) q += 1;
        }
    }
    return uint(clamp(q, 0, 255));
}

[numthreads(16, 16, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    int dx = int(tid.x);
    int dy = int(tid.y);
    if (dx >= dst_w || dy >= dst_h) return;

    bool clip_en = (flags & 1u) != 0u;
    uint def_a   = (flags >> 8) & 0xFFu;
    uint def_px  = (def_a << 24) | 0x00FFFFFFu;

    int wx_dst = dst_x0 + dx;
    int wy_dst = dst_y0 + dy;
    int tc = clamp((wx_dst >> 8) - dst_tx0, 0, 7);
    int tr = clamp((wy_dst >> 8) - dst_ty0, 0, 7);
    uint4 ct = col_tiles[tc];
    uint4 rt = row_tiles[tr];
    uint ldx = uint(wx_dst - asint(ct.x));
    uint ldy = uint(wy_dst - asint(rt.x));

    int ix, iy;
    uint fx, fy;
    fp64_advance(ct.y, asint(ct.z), step_x_lo, step_x_hi, ldx, ix, fx);
    fp64_advance(rt.y, asint(rt.z), step_y_lo, step_y_hi, ldy, iy, fy);

    if (clip_en) {
        if (ix < sx0)     { ix = sx0;    fx = 0u; }
        if (ix >= sx1_m1) { ix = sx1_m1; fx = 0u; }
        if (iy < sy0)     { iy = sy0;    fy = 0u; }
        if (iy >= sy1_m1) { iy = sy1_m1; fy = 0u; }
    }
    if (ix < vs_x0 || ix >= vs_x1 || iy < vs_y0 || iy >= vs_y1) {
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0u;
        return;
    }

    int slot_interior = -2;
    if (ix - 1 >= lock_x0 && ix + 2 < lock_x1 && iy - 1 >= lock_y0 && iy + 2 < lock_y1) {
        int lx = ix & 255, ly = iy & 255;
        if (lx >= 1 && lx <= 253 && ly >= 1 && ly <= 253) {
            int gx = (ix >> 8) - tx0;
            int gy = (iy >> 8) - ty0;
            slot_interior = g_grid_slots[gy * gw + gx];
            if (slot_interior < 0 && def_a == 0u) {
                g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0x00FFFFFFu;
                return;
            }
        }
    }

    if (fx == 0u && fy == 0u) {
        uint p = (slot_interior >= 0)
            ? g_tile_pool.Load(int4(ix & 255, iy & 255, slot_interior, 0))
            : fetch_px(ix, iy, def_px);
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = ((p >> 24) == 0u) ? 0x00FFFFFFu : p;
        return;
    }

    int4 wxv = g_keys_lut[fx];
    int4 wyv = g_keys_lut[fy];
    int wx[4] = { wxv.x, wxv.y, wxv.z, wxv.w };
    int wy[4] = { wyv.x, wyv.y, wyv.z, wyv.w };

    int r0 = (fy == 0u) ? 1 : 0;
    int r1 = (fy == 0u) ? 2 : 4;
    int c0 = (fx == 0u) ? 1 : 0;
    int c1 = (fx == 0u) ? 2 : 4;

    int sum_w = 0;
    int a_sum = 0;
    int sBh = 0, sBl = 0, sGh = 0, sGl = 0, sRh = 0, sRl = 0;
    int uB = 0, uG = 0, uR = 0;
    uint first_a = 0xFFFFFFFFu;
    bool all_same = true;
    bool any_nz = false;

    int base_lx = (ix - 1) & 255;
    int base_ly = (iy - 1) & 255;

    if (slot_interior == -1) {
        // Uniform null interior tile with def_a > 0: exact match to file_load_turbo.hpp:3304
        [loop]
        for (int r = r0; r < r1; ++r) {
            int wr = wy[r];
            [loop]
            for (int c = c0; c < c1; ++c) {
                sum_w += (fy == 0u) ? wx[c] : ((fx == 0u) ? wr : mul_shr16(wr, wx[c]));
            }
        }
        int as = int(def_a) * sum_w;
        uint out_a = (as <= 0) ? 0u : ((as >= 0xFF0000) ? 255u : uint((as + 0x8000) >> 16));
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0x00FFFFFFu | (out_a << 24);
        return;
    }

    [loop]
    for (int r = r0; r < r1; ++r) {
        int wr = wy[r];
        [loop]
        for (int c = c0; c < c1; ++c) {
            uint p = (slot_interior >= 0)
                ? g_tile_pool.Load(int4(base_lx + c, base_ly + r, slot_interior, 0))
                : fetch_px(ix - 1 + c, iy - 1 + r, def_px);
            int wt = (fy == 0u) ? wx[c] : ((fx == 0u) ? wr : mul_shr16(wr, wx[c]));
            sum_w += wt;
            uint a = p >> 24;
            if (first_a == 0xFFFFFFFFu) first_a = a;
            else if (a != first_a) all_same = false;
            if (a != 0u) {
                any_nz = true;
                int b  = int(p & 255u);
                int g  = int((p >> 8) & 255u);
                int rv = int((p >> 16) & 255u);
                uB += b * wt; uG += g * wt; uR += rv * wt;
                int aw = int(a) * wt;
                a_sum += aw;
                int aw_h = aw >> 8, aw_l = aw & 255;
                sBh += b * aw_h; sBl += b * aw_l;
                sGh += g * aw_h; sGl += g * aw_l;
                sRh += rv * aw_h; sRl += rv * aw_l;
            }
        }
    }

    if (!any_nz) {
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0x00FFFFFFu;
        return;
    }

    if (all_same) {
        int as = int(first_a) * sum_w;
        if (as <= 0) {
            g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0x00FFFFFFu;
            return;
        }
        uint out_a = (as >= 0xFF0000) ? 255u : uint((as + 0x8000) >> 16);
        uint oB, oG, oR;
        if (sum_w == 65536) {
            oB = uint(clamp((uB + 32768) >> 16, 0, 255));
            oG = uint(clamp((uG + 32768) >> 16, 0, 255));
            oR = uint(clamp((uR + 32768) >> 16, 0, 255));
        } else {
            int hs = sum_w >> 1;
            oB = uint(clamp((uB + hs) / sum_w, 0, 255));
            oG = uint(clamp((uG + hs) / sum_w, 0, 255));
            oR = uint(clamp((uR + hs) / sum_w, 0, 255));
        }
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = oB | (oG << 8) | (oR << 16) | (out_a << 24);
        return;
    }

    if (a_sum <= 0) {
        g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = 0x00FFFFFFu;
        return;
    }
    uint out_a = (a_sum >= 0xFF0000) ? 255u : uint((a_sum + 0x8000) >> 16);
    uint oB = exact_div_clamp_u8(sBh, sBl, a_sum);
    uint oG = exact_div_clamp_u8(sGh, sGl, a_sum);
    uint oR = exact_div_clamp_u8(sRh, sRl, a_sum);
    g_out_bgra[uint(dy) * uint(dst_w) + uint(dx)] = oB | (oG << 8) | (oR << 16) | (out_a << 24);
}
)HLSL";
}

// ============================================================================
// Fast AVX2 Tile Pack (CSP planar alpha + RGB -> 32-bit BGRA for VRAM upload)
// and Fast AVX2 Row Unpack (32-bit BGRA -> CSP dst_alpha + dst_rgb)
// ============================================================================
inline void gpu_bicubic_pack_csp_tile_bgra32(
    const uint8_t* raw,
    int32_t        src_astr,
    int32_t        src_rstr,
    int32_t        src_rgb_off,
    int32_t        src_rbpp,
    int32_t        eff_num_ch,
    uint8_t*       dst_mapped,
    uint32_t       dst_row_pitch
) noexcept {
    if (eff_num_ch == 0 || src_rbpp <= 0) {
        // Alpha-only mask tile -> pack 0x00FFFFFF | (A << 24)
        const __m256i v_fff = _mm256_set1_epi32(0x00FFFFFF);
        for (int32_t y = 0; y < 256; ++y) {
            const uint8_t* sa = raw + static_cast<size_t>(y) * static_cast<size_t>(src_astr);
            auto* dst = reinterpret_cast<uint32_t*>(dst_mapped + static_cast<size_t>(y) * dst_row_pitch);
            for (int32_t x = 0; x < 256; x += 8) {
                const __m128i a8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa + x));
                const __m256i a32 = _mm256_slli_epi32(_mm256_cvtepu8_epi32(a8), 24);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), _mm256_or_si256(v_fff, a32));
            }
        }
        return;
    }
    if (src_rbpp == 4 && eff_num_ch == 3) {
        // Hot path (100% of CSP 8-bit color layers): 4-byte BGRX + 1-byte Alpha -> packed BGRA32 via AVX2!
        const __m256i v_bgr_mask = _mm256_set1_epi32(0x00FFFFFF);
        for (int32_t y = 0; y < 256; ++y) {
            const uint8_t* sa = raw + static_cast<size_t>(y) * static_cast<size_t>(src_astr);
            const uint8_t* sr = raw + static_cast<size_t>(src_rgb_off) + static_cast<size_t>(y) * static_cast<size_t>(src_rstr);
            auto* dst = reinterpret_cast<uint32_t*>(dst_mapped + static_cast<size_t>(y) * dst_row_pitch);
            for (int32_t x = 0; x < 256; x += 8) {
                const __m256i bgrx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sr + x * 4));
                const __m128i a8   = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa + x));
                const __m256i a32  = _mm256_slli_epi32(_mm256_cvtepu8_epi32(a8), 24);
                const __m256i bgra = _mm256_or_si256(_mm256_and_si256(bgrx, v_bgr_mask), a32);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), bgra);
            }
        }
        return;
    }
    if (src_rbpp == 3 && eff_num_ch == 3) {
        for (int32_t y = 0; y < 256; ++y) {
            const uint8_t* sa = raw + static_cast<size_t>(y) * static_cast<size_t>(src_astr);
            const uint8_t* sr = raw + static_cast<size_t>(src_rgb_off) + static_cast<size_t>(y) * static_cast<size_t>(src_rstr);
            auto* dst = reinterpret_cast<uint32_t*>(dst_mapped + static_cast<size_t>(y) * dst_row_pitch);
            for (int32_t x = 0; x < 256; ++x) {
                const uint8_t* p = sr + x * 3;
                dst[x] = static_cast<uint32_t>(p[0]) |
                         (static_cast<uint32_t>(p[1]) << 8) |
                         (static_cast<uint32_t>(p[2]) << 16) |
                         (static_cast<uint32_t>(sa[x]) << 24);
            }
        }
        return;
    }
    // Generic 1..2 channel fallback
    for (int32_t y = 0; y < 256; ++y) {
        const uint8_t* sa = raw + static_cast<size_t>(y) * static_cast<size_t>(src_astr);
        const uint8_t* sr = raw + static_cast<size_t>(src_rgb_off) + static_cast<size_t>(y) * static_cast<size_t>(src_rstr);
        auto* dst = reinterpret_cast<uint32_t*>(dst_mapped + static_cast<size_t>(y) * dst_row_pitch);
        for (int32_t x = 0; x < 256; ++x) {
            uint32_t v = 0;
            for (int32_t c = 0; c < eff_num_ch; ++c) {
                v |= static_cast<uint32_t>(sr[x * src_rbpp + c]) << (c * 8);
            }
            dst[x] = v | (static_cast<uint32_t>(sa[x]) << 24);
        }
    }
}

inline void gpu_bicubic_unpack_bgra32_row(
    const uint32_t* src_bgra,
    int32_t         count,
    uint8_t*        dst_alpha,
    uint8_t*        dst_rgb,
    int32_t         dst_rbpp,
    int32_t         eff_num_ch
) noexcept {
    if (count <= 0 || !dst_alpha) return;
    if (eff_num_ch == 0 || !dst_rgb) {
        int32_t x = 0;
        const __m256i shuf_a = _mm256_setr_epi8(
            3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
            3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
        for (; x + 8 <= count; x += 8) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_bgra + x));
            const __m256i p = _mm256_shuffle_epi8(v, shuf_a);
            const uint32_t lo = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p)));
            const uint32_t hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p, 1)));
            std::memcpy(dst_alpha + x, &lo, 4);
            std::memcpy(dst_alpha + x + 4, &hi, 4);
        }
        for (; x < count; ++x) dst_alpha[x] = static_cast<uint8_t>(src_bgra[x] >> 24);
        return;
    }
    if (dst_rbpp == 4 && eff_num_ch == 3) {
        // Preserve dst byte 3 exactly like CPU Engine 81b (`bicubic_write_px_u32` for num_ch==3)
        int32_t x = 0;
        const __m256i v_bgr_mask = _mm256_set1_epi32(0x00FFFFFF);
        const __m256i v_x_mask   = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i shuf_a = _mm256_setr_epi8(
            3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
            3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
        for (; x + 8 <= count; x += 8) {
            const __m256i v   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_bgra + x));
            const __m256i old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_rgb + x * 4));
            const __m256i out = _mm256_or_si256(_mm256_and_si256(v, v_bgr_mask), _mm256_and_si256(old, v_x_mask));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + x * 4), out);
            const __m256i p = _mm256_shuffle_epi8(v, shuf_a);
            const uint32_t lo = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(p)));
            const uint32_t hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(p, 1)));
            std::memcpy(dst_alpha + x, &lo, 4);
            std::memcpy(dst_alpha + x + 4, &hi, 4);
        }
        for (; x < count; ++x) {
            const uint32_t v = src_bgra[x];
            dst_alpha[x] = static_cast<uint8_t>(v >> 24);
            uint8_t* dp = dst_rgb + x * 4;
            dp[0] = static_cast<uint8_t>(v);
            dp[1] = static_cast<uint8_t>(v >> 8);
            dp[2] = static_cast<uint8_t>(v >> 16);
        }
        return;
    }
    if (dst_rbpp == 3 && eff_num_ch == 3) {
        for (int32_t x = 0; x < count; ++x) {
            const uint32_t v = src_bgra[x];
            dst_alpha[x] = static_cast<uint8_t>(v >> 24);
            uint8_t* dp = dst_rgb + x * 3;
            dp[0] = static_cast<uint8_t>(v);
            dp[1] = static_cast<uint8_t>(v >> 8);
            dp[2] = static_cast<uint8_t>(v >> 16);
        }
        return;
    }
    for (int32_t x = 0; x < count; ++x) {
        const uint32_t v = src_bgra[x];
        dst_alpha[x] = static_cast<uint8_t>(v >> 24);
        uint8_t* dp = dst_rgb + x * dst_rbpp;
        for (int32_t c = 0; c < eff_num_ch; ++c) dp[c] = static_cast<uint8_t>(v >> (c * 8));
    }
}

// ============================================================================
// Pure Testable Geometry / Prefetch Planner
// ============================================================================
struct GpuRect {
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int32_t width()  const noexcept { return (x1 > x0) ? (x1 - x0) : 0; }
    int32_t height() const noexcept { return (y1 > y0) ? (y1 - y0) : 0; }
    int64_t area()   const noexcept { return static_cast<int64_t>(width()) * static_cast<int64_t>(height()); }
    bool    contains(const GpuRect& o) const noexcept {
        return x0 <= o.x0 && y0 <= o.y0 && x1 >= o.x1 && y1 >= o.y1;
    }
};

// Decide the GPU render rect for a ResampleRect call:
// - Prefetches the entire transformed layer (`layer_rc`) when `<= 1,048,576 px` (e.g. 960x540)
//   and tile-origin aligned with CSP's TileIter (`<= 8` tiles in X and Y -> max 2048x2048).
// - Otherwise caps to a single-tile or `1024x512` tile-aligned macro-tile around `clip_rc`
//   so huge 4K canvases never waste GPU work on unrequested off-screen tiles.
inline GpuRect plan_gpu_bicubic_render_rect(
    const GpuRect& clip_rc,
    const GpuRect& layer_rc,
    int32_t        max_prefetch_px = 1048576
) noexcept {
    if (clip_rc.x0 < 0 || clip_rc.y0 < 0 || clip_rc.width() <= 0 || clip_rc.height() <= 0) {
        return GpuRect{};
    }
    const bool aligned_to_layer =
        layer_rc.contains(clip_rc) &&
        layer_rc.x0 >= 0 && layer_rc.y0 >= 0 &&
        (clip_rc.x0 == layer_rc.x0 || (clip_rc.x0 & 255) == 0) &&
        (clip_rc.y0 == layer_rc.y0 || (clip_rc.y0 & 255) == 0);

    if (aligned_to_layer) {
        const int32_t n_tx = ((layer_rc.x1 - 1) >> 8) - (layer_rc.x0 >> 8) + 1;
        const int32_t n_ty = ((layer_rc.y1 - 1) >> 8) - (layer_rc.y0 >> 8) + 1;
        if (n_tx <= 8 && n_ty <= 8 && layer_rc.area() <= max_prefetch_px) {
            return layer_rc;
        }
        // Macro-tile prefetch (up to 1024x512 = 4x2 tiles = 512 Kpx) for large 4K canvases
        const int32_t mx0 = std::max(layer_rc.x0, clip_rc.x0 & ~1023);
        const int32_t my0 = std::max(layer_rc.y0, clip_rc.y0 & ~511);
        const int32_t mx1 = std::min(layer_rc.x1, (clip_rc.x0 & ~1023) + 1024);
        const int32_t my1 = std::min(layer_rc.y1, (clip_rc.y0 & ~511) + 512);
        const GpuRect macro{ mx0, my0, mx1, my1 };
        if (macro.contains(clip_rc) && macro.area() <= max_prefetch_px) {
            const int32_t mtx = ((macro.x1 - 1) >> 8) - (macro.x0 >> 8) + 1;
            const int32_t mty = ((macro.y1 - 1) >> 8) - (macro.y0 >> 8) + 1;
            if (mtx <= 8 && mty <= 8) return macro;
        }
    }
    // Single-request rect (still checked for <= 8 tiles & <= max_prefetch_px)
    const int32_t ctx = ((clip_rc.x1 - 1) >> 8) - (clip_rc.x0 >> 8) + 1;
    const int32_t cty = ((clip_rc.y1 - 1) >> 8) - (clip_rc.y0 >> 8) + 1;
    if (ctx <= 8 && cty <= 8 && clip_rc.area() <= max_prefetch_px) {
        return clip_rc;
    }
    return GpuRect{};
}

// ============================================================================
// Lock-Free O(1) Per-Tile Write Epoch Table (2-ns bump in TileEntry::UnlockWrite)
// ============================================================================
struct GpuTileEpochTable {
    static constexpr size_t kBuckets = 65536u;
    static constexpr size_t kMask    = kBuckets - 1u;

    struct SeqEntry {
        std::atomic<uintptr_t> tag{0};
        std::atomic<uint64_t>  seq{0};
    };
    static constexpr size_t kSeqSets = 16384u;
    static constexpr size_t kSeqMask = kSeqSets - 1u;
    static constexpr size_t kSeqWays = 4u;

    std::atomic<uint64_t> buckets[kBuckets]{};
    SeqEntry              seq_table[kSeqSets][kSeqWays]{};
    std::atomic<uint64_t> set_evict_seq[kSeqSets]{};
    std::atomic<uint64_t> global_write_seq{0};
    std::atomic<uint64_t> seq_evictions{0};
    std::atomic<bool>     active{false};
    std::atomic<int32_t>  extra_users{0};

    void add_extra_user() noexcept    { extra_users.fetch_add(1, std::memory_order_release); }
    void remove_extra_user() noexcept {
        int32_t cur = extra_users.load(std::memory_order_relaxed);
        while (cur > 0 && !extra_users.compare_exchange_weak(cur, cur - 1, std::memory_order_release)) {}
    }

    static size_t hash_ptr(const void* p) noexcept {
        uintptr_t x = reinterpret_cast<uintptr_t>(p);
        x ^= (x >> 17);
        x *= 0xBF58476D1CE4E5B9ULL;
        x ^= (x >> 31);
        return static_cast<size_t>(x) & kMask;
    }

    __forceinline void bump(const void* te, bool record_write_seq = true) noexcept {
        if ((!active.load(std::memory_order_relaxed) && extra_users.load(std::memory_order_relaxed) <= 0) || !te) return;
        const size_t idx = hash_ptr(te);
        buckets[idx].fetch_add(1u, std::memory_order_release);
        if (!record_write_seq) return;
        const uintptr_t ptr = reinterpret_cast<uintptr_t>(te);
        const size_t set = idx & kSeqMask;
        const uint64_t seq = global_write_seq.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        size_t victim = 0u;
        uint64_t min_seq = UINT64_MAX;
        for (size_t w = 0u; w < kSeqWays; ++w) {
            const uintptr_t t = seq_table[set][w].tag.load(std::memory_order_relaxed);
            if (t == ptr) {
                seq_table[set][w].seq.store(seq, std::memory_order_release);
                return;
            }
            if (t == 0u) {
                victim = w;
                min_seq = 0ULL;
            } else if (min_seq != 0ULL) {
                const uint64_t s = seq_table[set][w].seq.load(std::memory_order_relaxed);
                if (s < min_seq) {
                    min_seq = s;
                    victim = w;
                }
            }
        }
        if (min_seq != 0ULL) {
            uint64_t prev_ev = set_evict_seq[set].load(std::memory_order_relaxed);
            while (min_seq > prev_ev &&
                   !set_evict_seq[set].compare_exchange_weak(prev_ev, min_seq, std::memory_order_release, std::memory_order_relaxed)) {}
        }
        seq_table[set][victim].seq.store(0ULL, std::memory_order_relaxed);
        seq_table[set][victim].tag.store(ptr, std::memory_order_release);
        seq_table[set][victim].seq.store(seq, std::memory_order_release);
        if (min_seq != 0ULL) {
            seq_evictions.fetch_add(1ULL, std::memory_order_relaxed);
        }
    }

    __forceinline uint64_t read(const void* te) const noexcept {
        if (!te) return 0u;
        return buckets[hash_ptr(te)].load(std::memory_order_acquire);
    }

    __forceinline uint64_t read_write_seq(const void* te) const noexcept {
        if (!te) return 0ULL;
        const uintptr_t ptr = reinterpret_cast<uintptr_t>(te);
        const size_t set = hash_ptr(te) & kSeqMask;
        for (size_t w = 0u; w < kSeqWays; ++w) {
            const uintptr_t t0 = seq_table[set][w].tag.load(std::memory_order_acquire);
            if (t0 != ptr) continue;
            const uint64_t s = seq_table[set][w].seq.load(std::memory_order_acquire);
            const uintptr_t t1 = seq_table[set][w].tag.load(std::memory_order_acquire);
            if (t1 == ptr && s != 0ULL) return s;
        }
        return 0ULL;
    }

    __forceinline uint64_t read_write_seq_or_evict(const void* te, bool& out_from_evict) const noexcept {
        out_from_evict = false;
        const uint64_t exact = read_write_seq(te);
        if (exact != 0ULL || !te) return exact;
        const size_t set = hash_ptr(te) & kSeqMask;
        const uint64_t ev = set_evict_seq[set].load(std::memory_order_acquire);
        if (ev != 0ULL) {
            out_from_evict = true;
            return ev;
        }
        return 0ULL;
    }
};

// ============================================================================
// Request Descriptor (Passed from ResampleRectTurbo or Headless Unit Tests)
// ============================================================================
struct GpuBicubicResampleRequest {
    const void*   src_off       = nullptr;
    int32_t       src_off_w     = 0;
    int32_t       src_off_h     = 0;
    int32_t       tiles_x       = 0;
    int32_t       tiles_y       = 0;
    uint8_t*      te_beg        = nullptr; // CSP TileEntry array (0x48 stride), or nullptr in headless mock mode
    int32_t       dst_off_w     = 0;
    int32_t       dst_off_h     = 0;

    int32_t       src_clip[4]{};
    double        dst_bounds_d[4]{};
    GpuRect       clip_rc{};
    GpuRect       layer_rc{};

    double        scale_x       = 1.0;
    double        scale_y       = 1.0;
    double        off_x         = 0.0;
    double        off_y         = 0.0;
    int32_t       lock_x0       = 0;
    int32_t       lock_y0       = 0;
    int32_t       lock_x1       = 0;
    int32_t       lock_y1       = 0;
    int32_t       vs_x0         = 0;
    int32_t       vs_y0         = 0;
    int32_t       vs_x1         = 0;
    int32_t       vs_y1         = 0;
    int32_t       src_astr      = 256;
    int32_t       src_rstr      = 1024;
    int32_t       src_rgb_off   = 65536;
    int32_t       src_rbpp      = 4;
    int32_t       dst_rbpp      = 4;
    int32_t       eff_num_ch    = 3;
    uint8_t       def_a         = 0;
    bool          clip_en       = false;
    int32_t       flip_x        = 0;
    int32_t       flip_y        = 0;

    // Tile pin/unpin + dst tile writer callbacks (abstracts CSP vs unit-test mocks cleanly)
    using PinTileFn   = const uint8_t*(*)(void* ctx, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta);
    using UnpinTileFn = void(*)(void* ctx, const void* te);
    using WriteDstFn  = void(*)(void* ctx, const uint32_t* bgra_buf, int32_t buf_x0, int32_t buf_y0, int32_t buf_w, int32_t buf_h);
    // Optional fast non-pinning metadata reader for Ring-Hit validation (~0.3 us without LockRead!)
    using PeekTileFn  = void(*)(void* ctx, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta);

    void*         cb_ctx        = nullptr;
    PinTileFn     fn_pin        = nullptr;
    UnpinTileFn   fn_unpin      = nullptr;
    PeekTileFn    fn_peek       = nullptr;
    WriteDstFn    fn_write_dst  = nullptr;
};

// ============================================================================
// Pure Testable Adapter / Pool Policy
// ============================================================================
struct GpuAdapterInfo {
    uint32_t vendor_id       = 0u;
    uint32_t device_id       = 0u;
    uint32_t flags           = 0u;   // DXGI_ADAPTER_DESC1::Flags
    uint64_t dedicated_bytes = 0ULL;
    bool software() const noexcept { return vram_exempt::is_software_adapter(vendor_id, device_id, flags); }
};

// The configured adapter, else (-1, gone or a software renderer) the hardware one with the most memory of its own.
// Returns -1 when Windows lists no hardware adapter at all.
inline int32_t pick_resample_adapter(const GpuAdapterInfo* a, int32_t n, int32_t want_idx) noexcept {
    if (want_idx >= 0 && want_idx < n && !a[want_idx].software()) return want_idx;
    int32_t best = -1;
    for (int32_t i = 0; i < n; ++i) {
        if (!a[i].software() && (best < 0 || a[i].dedicated_bytes > a[best].dedicated_bytes)) best = i;
    }
    return best;
}

// At most a quarter of a graphics card's own memory. Integrated graphics (little or none) take the pool from system
// RAM, which CSP needs more, so they get a small fixed one.
inline int32_t resample_pool_cap_mb(int32_t cfg_mb, uint64_t dedicated_mb) noexcept {
    if (dedicated_mb < (vram_exempt::kIntegratedMaxDedicated >> 20)) return std::min<int32_t>(cfg_mb, 128);
    return std::min<int32_t>(cfg_mb, static_cast<int32_t>(std::min<uint64_t>(4096ULL, dedicated_mb / 4ULL)));
}

// ============================================================================
// Main Persistent-VRAM D3D11 Compute Engine (Engine 81c)
// ============================================================================
class GpuBicubicResampleEngine {
public:
    // Live telemetry counters (lock-free, exposed to cold_play_bench & stats)
    std::atomic<uint64_t> calls_handled{0};
    std::atomic<bool>     pixels_in_caches_{false};
    std::atomic<uint64_t> gpu_dispatches{0};
    std::atomic<uint64_t> ring_hits{0};
    std::atomic<uint64_t> tile_vram_hits{0};
    std::atomic<uint64_t> tile_vram_uploads{0};
    std::atomic<uint64_t> tile_vram_evictions{0};
    std::atomic<uint64_t> fallbacks{0};
    std::atomic<uint64_t> bypass_interactive{0};
    std::atomic<uint64_t> bypass_macro_tile{0};
    std::atomic<uint64_t> bypass_thrash{0};
    std::atomic<uint64_t> bypass_warming{0};
    std::atomic<uint64_t> pixels_served{0};
    std::atomic<uint32_t> active_pool_slots{0};
    std::atomic<uint32_t> active_pool_used{0};
    std::atomic<uint32_t> init_fail_step{0};
    std::atomic<uint32_t> init_fail_hr{0};
    std::atomic<uint32_t> self_test_us{0};   // known-answer check of the current device

    GpuTileEpochTable epoch_table;

    ~GpuBicubicResampleEngine() noexcept {
        shutdown(process_detaching_.load(std::memory_order_acquire));
    }

    // I-TEARDOWN: called on DLL_PROCESS_DETACH(process_terminating=true) so static destruction never
    // joins prewarm_thread_ or calls D3D11 COM Release() under the loader lock.
    void mark_process_detaching() noexcept {
        process_detaching_.store(true, std::memory_order_release);
    }

    // Called from detour_tile_unlock_write BEFORE releasing CSP's per-tile lock!
    __forceinline void on_tile_unlock_write(const void* te, bool record_write_seq = true) noexcept {
        epoch_table.bump(te, record_write_seq);
    }
    uint64_t seq_evictions() const noexcept {
        return epoch_table.seq_evictions.load(std::memory_order_relaxed);
    }
    uint64_t ring_hits_count() const noexcept {
        return ring_hits.load(std::memory_order_relaxed);
    }

    void configure(int32_t adapter_idx, int32_t vram_budget_mb) noexcept {
        join_prewarm_thread(false);
        std::lock_guard<std::mutex> lk(mtx_);
        const int32_t clamped_mb = std::clamp(vram_budget_mb, 64, 4096);
        if (adapter_idx != cfg_adapter_idx_ || clamped_mb != cfg_vram_mb_) {
            cfg_adapter_idx_ = adapter_idx;
            cfg_vram_mb_     = clamped_mb;
            if (initialized_) {
                release_d3d_locked(false);
                permanently_disabled_.store(false, std::memory_order_release);
            }
        }
    }

    // Called at the start of a multi-frame PlayStartCmd pre-render session:
    // resets the per-session thrash circuit breaker and optionally kicks off
    // non-blocking background D3D11 device + shader init so frame 1 never stalls ~500 ms.
    void begin_prerender_session(bool start_async_prewarm = true) noexcept {
        session_thrash_bypass_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            reset_session_counters_locked();
        }
        if (start_async_prewarm &&
            !initialized_atomic_.load(std::memory_order_acquire) &&
            is_ready_or_uninitialized()) {
            prewarm_async();
        }
    }

    // The user picked GPU again after a switch to the CPU: give this PC's driver one more try.
    void allow_device_retry() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        fault_streak_ = 0u;
        retry_at_ms_.store(0ULL, std::memory_order_relaxed);
        init_fail_step.store(0u, std::memory_order_relaxed);
        init_fail_hr.store(0u, std::memory_order_relaxed);
        permanently_disabled_.store(false, std::memory_order_release);
        session_thrash_bypass_.store(false, std::memory_order_release);
    }

    // Non-blocking background D3D11 device + HLSL shader warmup (idempotent).
    void prewarm_async() noexcept {
        if (initialized_atomic_.load(std::memory_order_acquire) ||
            !is_ready_or_uninitialized() ||
            shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> plk(prewarm_mtx_);
        if (initialized_atomic_.load(std::memory_order_acquire) ||
            permanently_disabled_.load(std::memory_order_relaxed) ||
            shutting_down_.load(std::memory_order_acquire) ||
            prewarm_running_.load(std::memory_order_acquire)) {
            return;
        }
        if (prewarm_thread_.joinable()) {
            prewarm_thread_.join();
        }
        prewarm_running_.store(true, std::memory_order_release);
        try {
            prewarm_thread_ = std::thread([this]() noexcept {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                if (!shutting_down_.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (!initialized_ && !permanently_disabled_.load(std::memory_order_relaxed) &&
                        !shutting_down_.load(std::memory_order_acquire)) {
                        init_d3d_locked();
                    }
                }
                prewarm_running_.store(false, std::memory_order_release);
            });
        } catch (...) {
            prewarm_running_.store(false, std::memory_order_release);
        }
    }

    // Frees host decoded-layer ring RAM immediately (keeps persistent VRAM tile pool warm!).
    // Called when PlayStartCmd completes and whenever CspMemPressureMonitor detects pressure.
    void release_ring_host_ram() noexcept {
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock()) return;
        release_ring_host_ram_locked();
    }

    // Frees all cached VRAM slots & host ring RAM cleanly (e.g. Stock Mode toggle or reset)
    // True once since the last call: this engine put GPU-made pixels into finished frames (independent of the stats).
    bool take_pixels_in_caches() noexcept { return pixels_in_caches_.exchange(false, std::memory_order_acq_rel); }

    void reset_caches() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        clear_caches_locked();
    }

    // Reclaims ~524 MB idle VRAM + separate D3D11 device + up to 256 MB ring RAM after 60s of inactivity
    // (or 5s under system memory pressure). Re-initializes lazily on next GPU bicubic call with 0 parity impact.
    bool maybe_reclaim_idle_vram(uint64_t now_ms, bool under_pressure, uint64_t idle_timeout_ms = 60000ULL) noexcept {
        if (!initialized_atomic_.load(std::memory_order_acquire)) return false;
        if (prewarm_running_.load(std::memory_order_acquire)) return false;
        const uint64_t last_ms = last_active_ms_.load(std::memory_order_relaxed);
        const uint64_t eff = under_pressure ? 5000ULL : idle_timeout_ms;
        if (last_ms > 0ULL && now_ms >= last_ms && (now_ms - last_ms) < eff) return false;
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock() || !initialized_) return false;
        // Re-check under lock so a concurrent dispatch can never be evicted mid-flight
        const uint64_t last_locked = last_active_ms_.load(std::memory_order_relaxed);
        if (last_locked > 0ULL && now_ms >= last_locked && (now_ms - last_locked) < eff) return false;
        clear_caches_locked();
        release_d3d_locked(false);
        return true;
    }

    void shutdown(bool process_terminating) noexcept {
        shutting_down_.store(true, std::memory_order_release);
        join_prewarm_thread(process_terminating);
        std::lock_guard<std::mutex> lk(mtx_);
        clear_caches_locked();
        if (!process_terminating) {
            release_d3d_locked(true);
        } else {
            epoch_table.active.store(false, std::memory_order_relaxed);
            initialized_ = false;
            initialized_atomic_.store(false, std::memory_order_release);
        }
        shutting_down_.store(false, std::memory_order_release);
    }

    bool is_ready_or_uninitialized() const noexcept {
        return !permanently_disabled_.load(std::memory_order_relaxed) && !in_retry_backoff();
    }

    // After a driver reset the engine stays on the CPU for kDeviceRetryMs before it creates a new device.
    bool in_retry_backoff() const noexcept {
        const uint64_t at = retry_at_ms_.load(std::memory_order_relaxed);
        return at != 0ULL && GetTickCount64() < at;
    }

    // ---- test seams (csp_turbo_tests.exe): Microsoft's software renderer in place of a graphics card ----
    enum class TestAdapter : uint8_t { None = 0, WarpAsHardware, WarpAsIs };
    void debug_set_adapter(TestAdapter a) noexcept { std::lock_guard<std::mutex> lk(mtx_); test_adapter_ = a; }
    void debug_corrupt_self_test(bool on) noexcept { std::lock_guard<std::mutex> lk(mtx_); test_corrupt_ = on; }
    void debug_fail_ring_alloc(bool on) noexcept { std::lock_guard<std::mutex> lk(mtx_); test_fail_ring_alloc_ = on; }
    bool debug_init() noexcept { std::lock_guard<std::mutex> lk(mtx_); return initialized_ || (!permanently_disabled_.load(std::memory_order_relaxed) && init_d3d_locked()); }
    void debug_device_error() noexcept { std::lock_guard<std::mutex> lk(mtx_); handle_device_error_locked(DXGI_ERROR_DEVICE_RESET); }
    void debug_expire_backoff() noexcept { retry_at_ms_.store(1ULL, std::memory_order_relaxed); }
    bool debug_permanently_disabled() const noexcept { return permanently_disabled_.load(std::memory_order_relaxed); }

    bool is_initialized() const noexcept {
        return initialized_atomic_.load(std::memory_order_acquire);
    }

    bool is_session_thrash_bypassed() const noexcept {
        return session_thrash_bypass_.load(std::memory_order_acquire);
    }

    const char* adapter_name() const noexcept {
        return adapter_name_;
    }

    bool try_resample_rect(const GpuBicubicResampleRequest& req, bool track, bool allow_sync_init = true) noexcept {
        if (!is_ready_or_uninitialized()) return false;
        if (session_thrash_bypass_.load(std::memory_order_acquire)) {
            if (track) bypass_thrash.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // GPU packs B,G,R,A into 32-bit R32_UINT -> supports 0-ch (alpha), 1..3-ch color.
        // 4-ch color + separate alpha (5 B/px CMYK+A) falls back cleanly to CPU Engine 81b.
        if (req.eff_num_ch < 0 || req.eff_num_ch > 3) return false;
        if (req.eff_num_ch > 0 && (req.src_rbpp < req.eff_num_ch || req.src_rbpp > 4 || req.dst_rbpp < req.eff_num_ch || req.dst_rbpp > 4)) {
            return false;
        }
        if (!req.fn_pin || !req.fn_unpin || !req.fn_write_dst) return false;

        const GpuRect render_rc = plan_gpu_bicubic_render_rect(req.clip_rc, req.layer_rc, kMaxOutPx);
        if (render_rc.width() <= 0 || render_rc.height() <= 0) {
            if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Whole-layer eligibility gate: zoomed-in canvases (> 1 Mpx -> 1024x512 macro-tiles)
        // and unaligned single-tile slices thrash the prefetch ring with 8x overdraw and serialize
        // 6 ParallelFor threads onto 1 mutex (measured 2.1x-8.9x slower than 6T AVX2 Engine 81b).
        // Route those lock-free to CPU AVX2 BEFORE acquiring mtx_!
        if (render_rc.x0 != req.layer_rc.x0 || render_rc.y0 != req.layer_rc.y0 ||
            render_rc.x1 != req.layer_rc.x1 || render_rc.y1 != req.layer_rc.y1) {
            if (track) bypass_macro_tile.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Skip GPU for tiny single-call rects that aren't part of a multi-tile layer (CPU AVX2 is < 25 us!)
        if (render_rc.area() < 16384 && render_rc.area() == req.clip_rc.area()) {
            return false;
        }

        // Live non-blocking init guard: never stall render threads ~500 ms for first-ever D3D11
        // device + HLSL compile; warm up asynchronously on a low-priority thread while AVX2 runs!
        if (!allow_sync_init && !initialized_atomic_.load(std::memory_order_acquire)) {
            prewarm_async();
            if (track) bypass_warming.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (permanently_disabled_.load(std::memory_order_relaxed)) return false;
        if (session_thrash_bypass_.load(std::memory_order_relaxed)) {
            if (track) bypass_thrash.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        if (!initialized_) {
            if (!allow_sync_init) {
                if (track) bypass_warming.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (!init_d3d_locked()) {
                if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        if (!run_request_locked(req, render_rc, track)) return false;
        fault_streak_ = 0u;
        return true;
    }

private:
    // One request on the live device: ring lookup, tile upload, dispatch, readback, fn_write_dst. false = nothing was
    // written and the CPU engine must draw it. The self-test runs through here too, so it proves the real path.
    bool run_request_locked(const GpuBicubicResampleRequest& req, const GpuRect& render_rc, bool track) noexcept {
        const uint64_t fmt_sig = make_fmt_sig(req);
        const LayerKey lkey    = make_layer_key(req, render_rc, fmt_sig);
        last_active_ms_.store(GetTickCount64(), std::memory_order_relaxed);

        // ====================================================================
        // STEP 1: Check 64-slot Decoded Layer Prefetch Ring (~10 us, 0 GPU sync!)
        // ====================================================================
        if (req.fn_peek) {
            if (DecodedLayerSlot* hit = find_valid_ring_hit_locked(lkey, req)) {
                touch_ring_locked(hit);
                ++sess_ring_hits_;
                req.fn_write_dst(req.cb_ctx, hit->pixels.data(), hit->rect.x0, hit->rect.y0,
                                 hit->rect.width(), hit->rect.height());
                pixels_in_caches_.store(true, std::memory_order_relaxed);
                if (track) {
                    calls_handled.fetch_add(1, std::memory_order_relaxed);
                    ring_hits.fetch_add(1, std::memory_order_relaxed);
                    pixels_served.fetch_add(static_cast<uint64_t>(req.clip_rc.area()), std::memory_order_relaxed);
                }
                return true;
            }
        }

        // ====================================================================
        // STEP 2: Compute overlapping source tile grid for `render_rc`
        // ====================================================================
        constexpr double kScale32 = 4294967296.0;
        const int64_t step_x = static_cast<int64_t>(req.scale_x * kScale32);
        const int64_t step_y = static_cast<int64_t>(req.scale_y * kScale32);
        const int32_t sx0 = req.src_clip[0], sy0 = req.src_clip[1];
        const int32_t sx1_m1 = req.src_clip[2] - 1, sy1_m1 = req.src_clip[3] - 1;
        auto clamp_sx = [&](int32_t v) noexcept -> int32_t {
            if (req.clip_en) { if (v < sx0) v = sx0; if (v >= sx1_m1) v = sx1_m1; }
            return v;
        };
        auto clamp_sy = [&](int32_t v) noexcept -> int32_t {
            if (req.clip_en) { if (v < sy0) v = sy0; if (v >= sy1_m1) v = sy1_m1; }
            return v;
        };

        const int64_t x_fp_first = static_cast<int64_t>((static_cast<double>(render_rc.x0) * req.scale_x + req.off_x) * kScale32);
        const int64_t x_fp_last  = static_cast<int64_t>((static_cast<double>(render_rc.x1 - 1) * req.scale_x + req.off_x) * kScale32);
        const int64_t y_fp_first = static_cast<int64_t>((static_cast<double>(render_rc.y0) * req.scale_y + req.off_y) * kScale32);
        const int64_t y_fp_last  = static_cast<int64_t>((static_cast<double>(render_rc.y1 - 1) * req.scale_y + req.off_y) * kScale32);

        const int32_t ix_f0 = static_cast<int32_t>(x_fp_first >> 32);
        const int32_t ix_f1 = static_cast<int32_t>(x_fp_last  >> 32);
        const int32_t iy_f0 = static_cast<int32_t>(y_fp_first >> 32);
        const int32_t iy_f1 = static_cast<int32_t>(y_fp_last  >> 32);
        const int32_t req_x0 = std::max(req.lock_x0, clamp_sx(std::min(ix_f0, ix_f1)) - 2);
        const int32_t req_x1 = std::min(req.lock_x1 - 1, clamp_sx(std::max(ix_f0, ix_f1)) + 3);
        const int32_t req_y0 = std::max(req.lock_y0, clamp_sy(std::min(iy_f0, iy_f1)) - 2);
        const int32_t req_y1 = std::min(req.lock_y1 - 1, clamp_sy(std::max(iy_f0, iy_f1)) + 3);

        int32_t tx0 = 0, tx1 = -1, ty0 = 0, ty1 = -1;
        if (req_x0 <= req_x1 && req_y0 <= req_y1) {
            tx0 = std::max(0, req_x0 >> 8);
            tx1 = std::min(req.tiles_x - 1, req_x1 >> 8);
            ty0 = std::max(0, req_y0 >> 8);
            ty1 = std::min(req.tiles_y - 1, req_y1 >> 8);
        }
        const int32_t gw = (tx1 >= tx0) ? (tx1 - tx0 + 1) : 0;
        const int32_t gh = (ty1 >= ty0) ? (ty1 - ty0 + 1) : 0;
        const int32_t n_grid = gw * gh;
        if (n_grid > kMaxGridTiles || n_grid > (pool_slots_ / 2)) {
            if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // ====================================================================
        // STEP 3: Pin overlapping source tiles & ensure VRAM residency (batched)
        // ====================================================================
        struct PinnedSrc {
            const void*    te;
            const uint8_t* raw;
            uintptr_t      tb_ptr;
            uintptr_t      tb_ctrl;
            uint64_t       epoch;
            int32_t        tx, ty;
            int32_t        grid_idx;
            int32_t        vram_slot;
            bool           need_upload;
        };
        PinnedSrc pinned[kMaxGridTiles]{};
        int32_t   grid_slots[kMaxGridTiles];
        int32_t   n_pinned = 0;
        int32_t   upload_list[kMaxGridTiles];
        int32_t   n_uploads = 0;
        uint64_t  local_hits = 0, local_uploads = 0, local_evictions = 0;

        // Collect ring validation metadata in scratch vector (never evict a ring slot unless we store into it!)
        bool store_in_ring = (render_rc.area() > req.clip_rc.area()) && (req.fn_peek != nullptr);
        if (store_in_ring) {
            tmp_used_tiles_.clear();
            try {
                tmp_used_tiles_.reserve(static_cast<size_t>(n_grid));
            } catch (...) {
                store_in_ring = false;   // out of memory: draw this tile only
            }
        }

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t gidx = (ty - ty0) * gw + (tx - tx0);
                const void* te = nullptr;
                uintptr_t tb_ptr = 0, tb_meta = 0;
                const uint8_t* raw = req.fn_pin(req.cb_ctx, tx, ty, &te, &tb_ptr, &tb_meta);
                const uint64_t ep = epoch_table.read(te);
                if (store_in_ring) {
                    tmp_used_tiles_.push_back(UsedTileStamp{ tx, ty, te, tb_ptr, tb_meta, ep });
                }

                if (!raw) {
                    grid_slots[gidx] = -1;
                    continue;
                }

                // Acquire or reuse persistent VRAM slot (protecting slots already selected in this call!)
                bool need_up = false;
                bool did_evict = false;
                const int32_t slot = acquire_vram_slot_locked(te, raw, tb_ptr, tb_meta, ep, fmt_sig, current_dispatch_seq_, need_up, did_evict);
                if (did_evict) ++local_evictions;
                if (slot < 0) {
                    // Out of memory (n_grid <= pool_slots_ / 2, so a slot always exists): cleanly unpin and fall back!
                    // The tiles picked so far were never uploaded: their slots must not pass for resident.
                    for (int32_t k = n_pinned - 1; k >= 0; --k) {
                        if (pinned[k].need_upload) slots_[pinned[k].vram_slot].raw = nullptr;
                        req.fn_unpin(req.cb_ctx, pinned[k].te);
                    }
                    if (raw) req.fn_unpin(req.cb_ctx, te);
                    if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                grid_slots[gidx] = slot;
                pinned[n_pinned] = PinnedSrc{ te, raw, tb_ptr, tb_meta, ep, tx, ty, gidx, slot, need_up };
                if (need_up) {
                    upload_list[n_uploads++] = n_pinned;
                    ++local_uploads;
                } else {
                    ++local_hits;
                }
                ++n_pinned;
            }
        }
        ++current_dispatch_seq_;

        // Batched upload of missing/dirty tiles (up to 16 tiles per single Map/Unmap!)
        bool gpu_ok = true;
        for (int32_t u = 0; u < n_uploads && gpu_ok; u += kUploadBatchTiles) {
            const int32_t batch_n = std::min<int32_t>(kUploadBatchTiles, n_uploads - u);
            D3D11_MAPPED_SUBRESOURCE ms{};
            const HRESULT hr = ctx_->Map(tex_upload_, 0u, D3D11_MAP_WRITE, 0u, &ms);
            if (FAILED(hr) || !ms.pData) {
                gpu_ok = false;
                break;
            }
            auto* mapped_base = reinterpret_cast<uint8_t*>(ms.pData);
            for (int32_t b = 0; b < batch_n; ++b) {
                const PinnedSrc& ps = pinned[upload_list[u + b]];
                uint8_t* dst_slice = mapped_base + static_cast<size_t>(b) * 256u * ms.RowPitch;
                gpu_bicubic_pack_csp_tile_bgra32(
                    ps.raw, req.src_astr, req.src_rstr, req.src_rgb_off,
                    req.src_rbpp, req.eff_num_ch, dst_slice, ms.RowPitch
                );
            }
            ctx_->Unmap(tex_upload_, 0u);
            for (int32_t b = 0; b < batch_n; ++b) {
                const PinnedSrc& ps = pinned[upload_list[u + b]];
                D3D11_BOX src_box{ 0u, static_cast<UINT>(b * 256), 0u, 256u, static_cast<UINT>((b + 1) * 256), 1u };
                ctx_->CopySubresourceRegion(
                    tex_pool_, static_cast<UINT>(ps.vram_slot), 0u, 0u, 0u,
                    tex_upload_, 0u, &src_box
                );
            }
        }

        // Unpin every pinned TileEntry in reverse order immediately after staging pack!
        for (int32_t k = n_pinned - 1; k >= 0; --k) {
            req.fn_unpin(req.cb_ctx, pinned[k].te);
        }

        if (!gpu_ok) {
            handle_device_error_locked();
            if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // ====================================================================
        // STEP 4: Upload grid slots + exact per-tile cbuffer & dispatch CS_5_0
        // ====================================================================
        const int32_t rw = render_rc.width();
        const int32_t rh = render_rc.height();
        const size_t  out_px = static_cast<size_t>(rw) * static_cast<size_t>(rh);

        if (n_grid > 0) {
            D3D11_MAPPED_SUBRESOURCE ms{};
            if (FAILED(ctx_->Map(buf_grid_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &ms)) || !ms.pData) {
                handle_device_error_locked();
                if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            std::memcpy(ms.pData, grid_slots, static_cast<size_t>(n_grid) * sizeof(int32_t));
            ctx_->Unmap(buf_grid_, 0u);
        }

        GpuParamsCB cb{};
        cb.dst_x0    = render_rc.x0;
        cb.dst_y0    = render_rc.y0;
        cb.dst_w     = rw;
        cb.dst_h     = rh;
        cb.tx0       = tx0;
        cb.ty0       = ty0;
        cb.gw        = gw;
        cb.gh        = gh;
        cb.lock_x0   = req.lock_x0;
        cb.lock_y0   = req.lock_y0;
        cb.lock_x1   = req.lock_x1;
        cb.lock_y1   = req.lock_y1;
        cb.sx0       = sx0;
        cb.sy0       = sy0;
        cb.sx1_m1    = sx1_m1;
        cb.sy1_m1    = sy1_m1;
        cb.vs_x0     = req.vs_x0;
        cb.vs_y0     = req.vs_y0;
        cb.vs_x1     = req.vs_x1;
        cb.vs_y1     = req.vs_y1;
        cb.flags     = (req.clip_en ? 1u : 0u) | (static_cast<uint32_t>(req.def_a) << 8);
        cb.dst_tx0   = render_rc.x0 >> 8;
        cb.dst_ty0   = render_rc.y0 >> 8;
        cb.step_x_lo = static_cast<uint32_t>(step_x);
        cb.step_x_hi = static_cast<int32_t>(step_x >> 32);
        cb.step_y_lo = static_cast<uint32_t>(step_y);
        cb.step_y_hi = static_cast<int32_t>(step_y >> 32);

        for (int32_t tc = 0; tc < 8; ++tc) {
            const int32_t orig_x = (tc == 0) ? render_rc.x0 : ((cb.dst_tx0 + tc) << 8);
            const int64_t fp = static_cast<int64_t>((static_cast<double>(orig_x) * req.scale_x + req.off_x) * kScale32);
            cb.col_tiles[tc][0] = static_cast<uint32_t>(orig_x);
            cb.col_tiles[tc][1] = static_cast<uint32_t>(fp);
            cb.col_tiles[tc][2] = static_cast<uint32_t>(static_cast<int32_t>(fp >> 32));
            cb.col_tiles[tc][3] = 0u;
        }
        for (int32_t tr = 0; tr < 8; ++tr) {
            const int32_t orig_y = (tr == 0) ? render_rc.y0 : ((cb.dst_ty0 + tr) << 8);
            const int64_t fp = static_cast<int64_t>((static_cast<double>(orig_y) * req.scale_y + req.off_y) * kScale32);
            cb.row_tiles[tr][0] = static_cast<uint32_t>(orig_y);
            cb.row_tiles[tr][1] = static_cast<uint32_t>(fp);
            cb.row_tiles[tr][2] = static_cast<uint32_t>(static_cast<int32_t>(fp >> 32));
            cb.row_tiles[tr][3] = 0u;
        }

        {
            D3D11_MAPPED_SUBRESOURCE ms{};
            if (FAILED(ctx_->Map(buf_cb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &ms)) || !ms.pData) {
                handle_device_error_locked();
                if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            std::memcpy(ms.pData, &cb, sizeof(cb));
            ctx_->Unmap(buf_cb_, 0u);
        }

        ID3D11ShaderResourceView* srvs[3] = { srv_pool_, srv_grid_, srv_lut_ };
        ctx_->CSSetShader(cs_, nullptr, 0u);
        ctx_->CSSetShaderResources(0u, 3u, srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &uav_out_, nullptr);
        ctx_->CSSetConstantBuffers(0u, 1u, &buf_cb_);

        ctx_->Dispatch(static_cast<UINT>((rw + 15) / 16), static_cast<UINT>((rh + 15) / 16), 1u);

        D3D11_BOX copy_box{ 0u, 0u, 0u, static_cast<UINT>(out_px * sizeof(uint32_t)), 1u, 1u };
        ctx_->CopySubresourceRegion(buf_stage_, 0u, 0u, 0u, 0u, buf_out_, 0u, &copy_box);

        D3D11_MAPPED_SUBRESOURCE rms{};
        const HRESULT map_hr = ctx_->Map(buf_stage_, 0u, D3D11_MAP_READ, 0u, &rms);
        if (FAILED(map_hr) || !rms.pData) {
            handle_device_error_locked();
            if (track) fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Save whole decoded layer in the 32-slot prefetch ring (for next ~11 tiles!)
        // OR if single-tile rect (not prefetched), write directly from staging with zero extra copy!
        DecodedLayerSlot* ring_slot = store_in_ring ? alloc_ring_slot_locked() : nullptr;
        if (ring_slot) {
            try {
                if (test_fail_ring_alloc_) throw std::bad_alloc();
                ring_slot->pixels.resize(out_px);
            } catch (...) {
                ring_slot = nullptr;   // out of memory: serve this tile from the readback buffer, cache nothing
            }
        }
        if (ring_slot) {
            std::memcpy(ring_slot->pixels.data(), rms.pData, out_px * sizeof(uint32_t));
            ctx_->Unmap(buf_stage_, 0u);

            ring_slot->key   = lkey;
            ring_slot->rect  = render_rc;
            ring_slot->used_tiles.swap(tmp_used_tiles_);
            ring_slot->valid = true;
            touch_ring_locked(ring_slot);

            req.fn_write_dst(req.cb_ctx, ring_slot->pixels.data(), render_rc.x0, render_rc.y0, rw, rh);
        } else {
            req.fn_write_dst(req.cb_ctx, reinterpret_cast<const uint32_t*>(rms.pData), render_rc.x0, render_rc.y0, rw, rh);
            ctx_->Unmap(buf_stage_, 0u);
        }

        ++sess_dispatches_;
        sess_vram_hits_      += local_hits;
        sess_vram_uploads_   += local_uploads;
        sess_vram_evictions_ += local_evictions;

        // Self-protecting thrash circuit breaker:
        //  1) VRAM working set exceeds pool_slots_ (e.g. >14 full-4K layers = >2048 tiles -> 10x slower than AVX2)
        //  2) Active layer count exceeds kRingSlots (64 -> <1 ring hit per dispatch -> 7-9x slower than AVX2)
        // Immediately trip lock-free bypass to 6T AVX2 Engine 81b and release host ring RAM!
        const bool vram_thrash =
            (pool_slots_ > 0) &&
            (sess_vram_evictions_ >= static_cast<uint64_t>(pool_slots_ / 2)) &&
            (sess_vram_hits_ * 2ULL < sess_vram_uploads_);
        const bool ring_thrash =
            (sess_dispatches_ >= 96ULL) &&
            (sess_ring_hits_ < sess_dispatches_);
        if (vram_thrash || ring_thrash) {
            session_thrash_bypass_.store(true, std::memory_order_release);
            release_ring_host_ram_locked();
        }

        pixels_in_caches_.store(true, std::memory_order_relaxed);
        if (track) {
            calls_handled.fetch_add(1, std::memory_order_relaxed);
            gpu_dispatches.fetch_add(1, std::memory_order_relaxed);
            tile_vram_hits.fetch_add(local_hits, std::memory_order_relaxed);
            tile_vram_uploads.fetch_add(local_uploads, std::memory_order_relaxed);
            pixels_served.fetch_add(static_cast<uint64_t>(req.clip_rc.area()), std::memory_order_relaxed);
        }
        return true;
    }

    static constexpr int32_t  kMaxGridTiles     = 512;
    static constexpr int32_t  kUploadBatchTiles = 16;
    static constexpr int32_t  kMaxOutPx         = 1048576; // 1024x1024 = 4 MB staging
    static constexpr int32_t  kRingSlots        = 64;
    static constexpr uint64_t kDeviceRetryMs    = 5000ULL;
    static constexpr uint32_t kMaxFaultStreak   = 3u;      // faults without one good request in between

    using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    using PFN_D3DCompileFn       = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    struct alignas(16) GpuParamsCB {
        int32_t  dst_x0, dst_y0, dst_w, dst_h;
        int32_t  tx0, ty0, gw, gh;
        int32_t  lock_x0, lock_y0, lock_x1, lock_y1;
        int32_t  sx0, sy0, sx1_m1, sy1_m1;
        int32_t  vs_x0, vs_y0, vs_x1, vs_y1;
        uint32_t flags;
        int32_t  dst_tx0, dst_ty0, _pad0;
        uint32_t step_x_lo; int32_t step_x_hi;
        uint32_t step_y_lo; int32_t step_y_hi;
        uint32_t col_tiles[8][4];
        uint32_t row_tiles[8][4];
    };

    struct VramTileSlot {
        const void*    te          = nullptr;
        const uint8_t* raw         = nullptr;
        uintptr_t      tb_ptr      = 0;
        uintptr_t      tb_ctrl     = 0;
        uint64_t       epoch       = 0;
        uint64_t       fmt_sig     = 0;
        uint64_t       last_seq    = 0;
        int32_t        lru_prev    = -1;
        int32_t        lru_next    = -1;
        bool           occupied    = false;
    };

    struct LayerKey {
        const void* src_off = nullptr;
        uint64_t    fmt_sig = 0;
        GpuRect     render_rc{};
        int32_t     src_clip[4]{};
        uint64_t    bounds_bits[4]{};
        int32_t     src_grid[4]{};    // source width, height, tiles_x, tiles_y
        int32_t     lock_rc[4]{};
        int32_t     valid_rc[4]{};
        uint32_t    flags = 0;

        bool operator==(const LayerKey& o) const noexcept {
            return src_off == o.src_off &&
                   fmt_sig == o.fmt_sig &&
                   render_rc.x0 == o.render_rc.x0 && render_rc.y0 == o.render_rc.y0 &&
                   render_rc.x1 == o.render_rc.x1 && render_rc.y1 == o.render_rc.y1 &&
                   std::memcmp(src_clip, o.src_clip, sizeof(src_clip)) == 0 &&
                   std::memcmp(bounds_bits, o.bounds_bits, sizeof(bounds_bits)) == 0 &&
                   std::memcmp(src_grid, o.src_grid, sizeof(src_grid)) == 0 &&
                   std::memcmp(lock_rc, o.lock_rc, sizeof(lock_rc)) == 0 &&
                   std::memcmp(valid_rc, o.valid_rc, sizeof(valid_rc)) == 0 &&
                   flags == o.flags;
        }
    };

    struct UsedTileStamp {
        int32_t     tx, ty;
        const void* te;
        uintptr_t   tb_ptr;
        uintptr_t   tb_meta;
        uint64_t    epoch;
    };

    struct DecodedLayerSlot {
        LayerKey                   key{};
        GpuRect                    rect{};
        std::vector<uint32_t>      pixels;
        std::vector<UsedTileStamp> used_tiles;
        uint64_t                   lru_tick = 0;
        bool                       valid    = false;
    };

    static uint64_t make_fmt_sig(const GpuBicubicResampleRequest& r) noexcept {
        // rbpp and channels are 0..4; the RGB plane of a 256 px tile starts at 65536 or later (17+ bits).
        return (static_cast<uint64_t>(static_cast<uint32_t>(r.src_rbpp)) & 0xFULL) |
               ((static_cast<uint64_t>(static_cast<uint32_t>(r.eff_num_ch)) & 0xFULL) << 4) |
               ((static_cast<uint64_t>(static_cast<uint32_t>(r.src_astr)) & 0xFFFFULL) << 8) |
               ((static_cast<uint64_t>(static_cast<uint32_t>(r.src_rstr)) & 0xFFFFULL) << 24) |
               ((static_cast<uint64_t>(static_cast<uint32_t>(r.src_rgb_off)) & 0xFFFFFFULL) << 40);
    }

    static LayerKey make_layer_key(const GpuBicubicResampleRequest& r, const GpuRect& render_rc, uint64_t fmt_sig) noexcept {
        LayerKey k{};
        k.src_off   = r.src_off;
        k.fmt_sig   = fmt_sig;
        k.render_rc = render_rc;
        std::memcpy(k.src_clip, r.src_clip, sizeof(k.src_clip));
        std::memcpy(k.bounds_bits, r.dst_bounds_d, sizeof(k.bounds_bits));
        const int32_t grid[4]  = { r.src_off_w, r.src_off_h, r.tiles_x, r.tiles_y };
        const int32_t lock[4]  = { r.lock_x0, r.lock_y0, r.lock_x1, r.lock_y1 };
        const int32_t valid[4] = { r.vs_x0, r.vs_y0, r.vs_x1, r.vs_y1 };
        std::memcpy(k.src_grid, grid, sizeof(k.src_grid));
        std::memcpy(k.lock_rc, lock, sizeof(k.lock_rc));
        std::memcpy(k.valid_rc, valid, sizeof(k.valid_rc));
        k.flags = (r.clip_en ? 1u : 0u) |
                  ((r.flip_x != 0 ? 1u : 0u) << 1) |
                  ((r.flip_y != 0 ? 1u : 0u) << 2) |
                  (static_cast<uint32_t>(r.def_a) << 8);
        return k;
    }

    DecodedLayerSlot* find_valid_ring_hit_locked(const LayerKey& lkey, const GpuBicubicResampleRequest& req) noexcept {
        for (int32_t i = 0; i < kRingSlots; ++i) {
            DecodedLayerSlot& s = ring_[i];
            if (!s.valid || !(s.key == lkey) || !s.rect.contains(req.clip_rc)) continue;
            // Verify every source tile used by this cached layer is still untouched!
            bool clean = true;
            for (const UsedTileStamp& st : s.used_tiles) {
                if (st.tx < 0 || st.ty < 0 || st.tx >= req.tiles_x || st.ty >= req.tiles_y) {
                    clean = false;
                    break;
                }
                const void* cur_te = nullptr;
                uintptr_t cur_tb = 0, cur_meta = 0;
                req.fn_peek(req.cb_ctx, st.tx, st.ty, &cur_te, &cur_tb, &cur_meta);
                if (cur_te != st.te || cur_tb != st.tb_ptr || cur_meta != st.tb_meta) {
                    clean = false;
                    break;
                }
                if (epoch_table.read(cur_te) != st.epoch) {
                    clean = false;
                    break;
                }
            }
            if (clean) return &s;
            s.valid = false; // Invalidated by a write/undo -> mark invalid immediately
        }
        return nullptr;
    }

    DecodedLayerSlot* alloc_ring_slot_locked() noexcept {
        int32_t victim = 0;
        uint64_t best_tick = UINT64_MAX;
        for (int32_t i = 0; i < kRingSlots; ++i) {
            if (!ring_[i].valid) return &ring_[i];
            if (ring_[i].lru_tick < best_tick) {
                best_tick = ring_[i].lru_tick;
                victim = i;
            }
        }
        return &ring_[victim];
    }

    void touch_ring_locked(DecodedLayerSlot* s) noexcept {
        s->lru_tick = ++ring_tick_;
    }

    // O(1) Intrusive LRU helpers for VRAM Tile Pool
    void lru_detach_locked(int32_t idx) noexcept {
        auto& n = slots_[idx];
        if (n.lru_prev >= 0) slots_[n.lru_prev].lru_next = n.lru_next;
        else lru_head_ = n.lru_next;
        if (n.lru_next >= 0) slots_[n.lru_next].lru_prev = n.lru_prev;
        else lru_tail_ = n.lru_prev;
        n.lru_prev = n.lru_next = -1;
    }

    void lru_push_front_locked(int32_t idx) noexcept {
        auto& n = slots_[idx];
        n.lru_prev = -1;
        n.lru_next = lru_head_;
        if (lru_head_ >= 0) slots_[lru_head_].lru_prev = idx;
        else lru_tail_ = idx;
        lru_head_ = idx;
    }

    int32_t acquire_vram_slot_locked(
        const void*    te,
        const uint8_t* raw,
        uintptr_t      tb_ptr,
        uintptr_t      tb_ctrl,
        uint64_t       epoch,
        uint64_t       fmt_sig,
        uint64_t       dispatch_seq,
        bool&          out_need_upload,
        bool&          out_evicted
    ) noexcept {
        out_evicted = false;
        auto it = te_to_slot_.find(te);
        if (it != te_to_slot_.end()) {
            const int32_t idx = it->second;
            VramTileSlot& s = slots_[idx];
            lru_detach_locked(idx);
            lru_push_front_locked(idx);
            s.last_seq = dispatch_seq;
            if (s.raw == raw && s.tb_ptr == tb_ptr && s.tb_ctrl == tb_ctrl &&
                s.epoch == epoch && s.fmt_sig == fmt_sig) {
                out_need_upload = false;
                return idx;
            }
            // Same TileEntry was modified / swapped -> reuse its VRAM slot and re-upload!
            s.raw     = raw;
            s.tb_ptr  = tb_ptr;
            s.tb_ctrl = tb_ctrl;
            s.epoch   = epoch;
            s.fmt_sig = fmt_sig;
            out_need_upload = true;
            return idx;
        }

        int32_t idx = -1;
        if (free_slot_cursor_ < pool_slots_) {
            idx = free_slot_cursor_++;
            active_pool_used.store(static_cast<uint32_t>(free_slot_cursor_), std::memory_order_relaxed);
        } else {
            // Walk from LRU tail skipping any slot already pinned in this exact dispatch
            int32_t cur = lru_tail_;
            while (cur >= 0 && slots_[cur].last_seq == dispatch_seq) {
                cur = slots_[cur].lru_prev;
            }
            if (cur < 0) return -1;
            idx = cur;
            lru_detach_locked(idx);
            if (slots_[idx].occupied && slots_[idx].te) {
                te_to_slot_.erase(slots_[idx].te);
                tile_vram_evictions.fetch_add(1, std::memory_order_relaxed);
                out_evicted = true;
            }
        }

        VramTileSlot& s = slots_[idx];
        s.te       = te;
        s.raw      = raw;
        s.tb_ptr   = tb_ptr;
        s.tb_ctrl  = tb_ctrl;
        s.epoch    = epoch;
        s.fmt_sig  = fmt_sig;
        s.last_seq = dispatch_seq;
        s.occupied = true;
        try {
            te_to_slot_[te] = idx;
        } catch (...) {
            s = VramTileSlot{};   // still in the pool, only empty
            lru_push_front_locked(idx);
            return -1;
        }
        lru_push_front_locked(idx);
        epoch_table.active.store(true, std::memory_order_release);
        out_need_upload = true;
        return idx;
    }

    void reset_session_counters_locked() noexcept {
        sess_dispatches_     = 0;
        sess_ring_hits_      = 0;
        sess_vram_hits_      = 0;
        sess_vram_uploads_   = 0;
        sess_vram_evictions_ = 0;
    }

    void release_ring_host_ram_locked() noexcept {
        for (int32_t i = 0; i < kRingSlots; ++i) {
            ring_[i].valid = false;
            ring_[i].pixels.clear();
            ring_[i].pixels.shrink_to_fit();
            ring_[i].used_tiles.clear();
            ring_[i].used_tiles.shrink_to_fit();
        }
        tmp_used_tiles_.clear();
        tmp_used_tiles_.shrink_to_fit();
    }

    void clear_caches_locked() noexcept {
        te_to_slot_.clear();
        for (auto& s : slots_) s = VramTileSlot{};
        lru_head_ = lru_tail_ = -1;
        free_slot_cursor_ = 0;
        active_pool_used.store(0u, std::memory_order_relaxed);
        epoch_table.active.store(false, std::memory_order_release);
        session_thrash_bypass_.store(false, std::memory_order_release);
        reset_session_counters_locked();
        release_ring_host_ram_locked();
    }

    void join_prewarm_thread(bool process_terminating) noexcept {
        std::lock_guard<std::mutex> plk(prewarm_mtx_);
        if (prewarm_thread_.joinable()) {
            if (process_terminating) {
                prewarm_thread_.detach();
            } else {
                prewarm_thread_.join();
            }
        }
    }

    // Leaves the GPU path alone for kDeviceRetryMs. Three faults without one good request in between end it until the
    // user picks GPU again (GpuHealth normally gets there first; it can be switched off).
    void back_off_locked(GpuFault f) noexcept {
        const uint64_t now = GetTickCount64();
        retry_at_ms_.store(now + kDeviceRetryMs, std::memory_order_relaxed);
        if (++fault_streak_ >= kMaxFaultStreak) permanently_disabled_.store(true, std::memory_order_release);
        GpuHealth::get().note(f, now);
    }

    // `hr` overrides the device's own answer (tests: a reset without resetting a driver).
    void handle_device_error_locked(HRESULT hr = S_OK) noexcept {
        const HRESULT rem = FAILED(hr) ? hr : (dev_ ? dev_->GetDeviceRemovedReason() : S_OK);
        init_fail_hr.store(static_cast<uint32_t>(FAILED(rem) ? rem : E_FAIL), std::memory_order_relaxed);
        clear_caches_locked();
        release_d3d_locked(false);
        back_off_locked(FAILED(rem) ? GpuFault::DeviceLost : GpuFault::None);
    }

    bool fail_init_locked(uint32_t step, HRESULT hr) noexcept {
        const HRESULT rem = dev_ ? dev_->GetDeviceRemovedReason() : S_OK;
        init_fail_step.store(step, std::memory_order_relaxed);
        init_fail_hr.store(static_cast<uint32_t>(FAILED(rem) ? rem : hr), std::memory_order_relaxed);
        release_d3d_locked(false);
        if (FAILED(rem))     back_off_locked(GpuFault::DeviceLost);
        else if (step == 3u) back_off_locked(GpuFault::DeviceCreate);   // a driver still coming back after a reset
        else                 permanently_disabled_.store(true, std::memory_order_release);
        return false;
    }

    bool reject_software_adapter_locked() noexcept {
        init_fail_step.store(13u, std::memory_order_relaxed);
        release_d3d_locked(false);
        permanently_disabled_.store(true, std::memory_order_release);
        GpuHealth::get().note(GpuFault::SoftwareAdapter, GetTickCount64());
        return false;
    }

    static bool adapter_info(IDXGIAdapter1* a, GpuAdapterInfo& out, char* name, int name_cap) noexcept {
        DXGI_ADAPTER_DESC1 d{};
        if (!a || FAILED(a->GetDesc1(&d))) return false;
        out = GpuAdapterInfo{ d.VendorId, d.DeviceId, d.Flags, static_cast<uint64_t>(d.DedicatedVideoMemory) };
        if (name) WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, name_cap, nullptr, nullptr);
        return true;
    }

    // Known-answer check: a synthetic 256 x 256 tile through the real upload, dispatch and readback, compared bit for
    // bit with what CPU Engine 81b draws. A driver or card that computes anything else never touches artwork.
    enum class SelfTest : uint8_t { Pass, WrongPixels, NoResult };
    SelfTest run_self_test_locked() noexcept {
        struct Case { int32_t sx0, sy0, sx1, sy1, dw, dh, flip_x; bool clip_en; uint8_t def_a; };
        static constexpr Case kCases[] = {
            {  0,  0, 256, 256, 101,  93, 0, true,  80u },   // downscale
            { 40, 36, 140, 128, 240, 200, 0, true,   0u },   // upscale of a part of the tile
            {  0,  0, 256, 256, 150, 130, 1, false,  0u },   // mirrored, soft outer edge
            { 64, 64, 192, 192, 128, 128, 0, true,   0u },   // 1:1 copy
        };
        struct Ctx { const uint8_t* tile; std::vector<uint32_t>* got; } ctx{};
        LARGE_INTEGER q0{}, q1{}, qf{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        SelfTest verdict = SelfTest::Pass;
        try {
            std::vector<uint8_t> tile(65536u + 256u * 1024u);
            for (uint32_t y = 0; y < 256u; ++y) {
                for (uint32_t x = 0; x < 256u; ++x) {
                    const uint32_t noise = (x * 2654435761u) ^ (y * 2246822519u) ^ ((x * y) << 7);
                    uint8_t a = static_cast<uint8_t>(x), px[3] = { static_cast<uint8_t>(noise >> 8), static_cast<uint8_t>(noise >> 16),
                                                                   static_cast<uint8_t>(noise >> 24) };
                    if (y >= 192u) {                                    // saturated and dark colours, hard opaque edges
                        const uint32_t c = (x >> 4) + ((y >> 3) & 7u);
                        a = (c & 1u) ? 255u : static_cast<uint8_t>(noise >> 11);
                        px[0] = (c & 2u) ? 255u : 0u; px[1] = (c & 4u) ? 255u : 1u; px[2] = (c & 8u) ? 254u : 3u;
                    } else if (x >= 96u && x < 160u && y >= 64u && y < 128u) {   // one flat colour (the all-same shortcut)
                        a = 137u; px[0] = 12u; px[1] = 200u; px[2] = 77u;
                    } else if (((x >> 5) ^ (y >> 5)) & 1u) {            // empty next to full
                        a = (noise & 0x100u) ? 0u : 255u;
                    }
                    tile[y * 256u + x] = a;
                    uint8_t* p = tile.data() + 65536u + y * 1024u + x * 4u;
                    p[0] = px[0]; p[1] = px[1]; p[2] = px[2]; p[3] = static_cast<uint8_t>(noise);
                }
            }
            std::vector<uint32_t> want, got;
            ctx.tile = tile.data();
            ctx.got  = &got;
            for (const Case& c : kCases) {
                GpuBicubicResampleRequest r{};
                r.src_off_w = r.src_off_h = 256;
                r.tiles_x = r.tiles_y = 1;
                r.dst_off_w = c.dw; r.dst_off_h = c.dh;
                r.src_clip[0] = c.sx0; r.src_clip[1] = c.sy0; r.src_clip[2] = c.sx1; r.src_clip[3] = c.sy1;
                r.dst_bounds_d[2] = c.dw; r.dst_bounds_d[3] = c.dh;
                r.clip_rc = r.layer_rc = GpuRect{ 0, 0, c.dw, c.dh };
                r.scale_x = static_cast<double>(c.sx1 - c.sx0) / c.dw;
                r.scale_y = static_cast<double>(c.sy1 - c.sy0) / c.dh;
                if (c.flip_x) r.scale_x = -r.scale_x;
                r.off_x = (static_cast<double>(c.flip_x ? c.sx1 : c.sx0) - 0.5) + 0.5 * r.scale_x;
                r.off_y = (static_cast<double>(c.sy0) - 0.5) + 0.5 * r.scale_y;
                r.lock_x1 = r.lock_y1 = 256;
                const int32_t soft = c.clip_en ? 0 : 1;
                r.vs_x0 = c.sx0 - 2 * soft; r.vs_y0 = c.sy0 - 2 * soft; r.vs_x1 = c.sx1 + soft; r.vs_y1 = c.sy1 + soft;
                r.def_a = c.def_a; r.clip_en = c.clip_en; r.flip_x = c.flip_x;
                r.cb_ctx = &ctx;
                r.fn_pin = [](void* p, int32_t, int32_t, const void** te, uintptr_t* tb, uintptr_t* meta) noexcept -> const uint8_t* {
                    const uint8_t* t = static_cast<Ctx*>(p)->tile;
                    *te = t; *tb = reinterpret_cast<uintptr_t>(t); *meta = 0u;
                    return t;
                };
                r.fn_unpin = [](void*, const void*) noexcept {};
                r.fn_write_dst = [](void* p, const uint32_t* px, int32_t, int32_t, int32_t w, int32_t h) noexcept {
                    std::memcpy(static_cast<Ctx*>(p)->got->data(), px, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                };
                const size_t n = static_cast<size_t>(c.dw) * static_cast<size_t>(c.dh);
                want.assign(n, 0u);
                got.assign(n, 0u);
                bicubic_cpu_reference_bgra32(r, tile.data(), want.data());
                if (!run_request_locked(r, r.layer_rc, false)) { verdict = SelfTest::NoResult; break; }
                if (test_corrupt_) got[n / 2u] ^= 0x00000100u;
                if (std::memcmp(want.data(), got.data(), n * 4u) != 0) { verdict = SelfTest::WrongPixels; break; }
            }
        } catch (...) {
            verdict = SelfTest::NoResult;
        }
        if (dev_) clear_caches_locked();   // the synthetic tile's address may be reused by a real one
        QueryPerformanceCounter(&q1);
        self_test_us.store(static_cast<uint32_t>(((q1.QuadPart - q0.QuadPart) * 1000000LL) / qf.QuadPart), std::memory_order_relaxed);
        return verdict;
    }

    bool init_d3d_locked() noexcept {
        if (in_retry_backoff()) return false;
        if (!create_d3d_locked()) return false;
        const SelfTest t = run_self_test_locked();
        if (t == SelfTest::NoResult) return dev_ ? fail_init_locked(12u, E_FAIL) : false;   // a lost device already backed off
        if (t == SelfTest::WrongPixels) {
            init_fail_step.store(12u, std::memory_order_relaxed);
            release_d3d_locked(false);
            permanently_disabled_.store(true, std::memory_order_release);
            GpuHealth::get().note(GpuFault::WrongPixels, GetTickCount64());
            return false;
        }
        init_fail_step.store(0u, std::memory_order_relaxed);
        init_fail_hr.store(0u, std::memory_order_relaxed);
        retry_at_ms_.store(0ULL, std::memory_order_relaxed);
        initialized_ = true;
        last_active_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        initialized_atomic_.store(true, std::memory_order_release);
        active_pool_slots.store(static_cast<uint32_t>(pool_slots_), std::memory_order_relaxed);
        return true;
    }

    bool create_d3d_locked() noexcept {
        if (!h_d3d11_)       h_d3d11_       = LoadLibraryW(L"d3d11.dll");
        if (!h_dxgi_)        h_dxgi_        = LoadLibraryW(L"dxgi.dll");
        if (!h_d3dcompiler_) h_d3dcompiler_ = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!h_d3d11_ || !h_dxgi_ || !h_d3dcompiler_) {
            return fail_init_locked(1u, E_FAIL);
        }

        auto fn_create_dev = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h_d3d11_, "D3D11CreateDevice"));
        auto fn_create_fac = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(h_dxgi_, "CreateDXGIFactory1"));
        auto fn_compile    = reinterpret_cast<PFN_D3DCompileFn>(GetProcAddress(h_d3dcompiler_, "D3DCompile"));
        if (!fn_create_dev || !fn_create_fac || !fn_compile) {
            return fail_init_locked(2u, E_FAIL);
        }

        IDXGIAdapter1* chosen_adapter = nullptr;
        GpuAdapterInfo ad{};
        ad.dedicated_bytes = 2048ULL << 20;   // unknown adapter
        adapter_name_[0] = '\0';

        IDXGIFactory1* fac = nullptr;
        if (test_adapter_ == TestAdapter::None &&
            SUCCEEDED(fn_create_fac(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) && fac) {
            static constexpr int32_t kMaxAdapters = 16;
            IDXGIAdapter1* list[kMaxAdapters]{};
            GpuAdapterInfo infos[kMaxAdapters]{};
            int32_t n = 0;
            while (n < kMaxAdapters && SUCCEEDED(fac->EnumAdapters1(static_cast<UINT>(n), &list[n])) && list[n]) {
                if (!adapter_info(list[n], infos[n], nullptr, 0)) infos[n].flags = DXGI_ADAPTER_FLAG_SOFTWARE;
                ++n;
            }
            const int32_t pick = pick_resample_adapter(infos, n, cfg_adapter_idx_);
            for (int32_t i = 0; i < n; ++i) {
                if (i == pick) chosen_adapter = list[i];
                else           list[i]->Release();
            }
            fac->Release();
            // No hardware in the list: the default adapter would be the software renderer.
            if (!chosen_adapter) return reject_software_adapter_locked();
        }

        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL out_fl = D3D_FEATURE_LEVEL_11_0;
        const D3D_DRIVER_TYPE drv = (test_adapter_ != TestAdapter::None) ? D3D_DRIVER_TYPE_WARP
                                  : (chosen_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE);
        HRESULT hr = fn_create_dev(chosen_adapter, drv, nullptr, 0u, levels, 2u, D3D11_SDK_VERSION, &dev_, &out_fl, &ctx_);
        if (chosen_adapter) chosen_adapter->Release();
        if (FAILED(hr) || !dev_ || !ctx_) {
            return fail_init_locked(3u, FAILED(hr) ? hr : E_FAIL);
        }
        // Ask the device itself which adapter it landed on.
        IDXGIDevice* dxgi_dev = nullptr;
        if (SUCCEEDED(dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) && dxgi_dev) {
            IDXGIAdapter* base = nullptr;
            IDXGIAdapter1* a1 = nullptr;
            if (SUCCEEDED(dxgi_dev->GetAdapter(&base)) && base) {
                if (SUCCEEDED(base->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&a1))) && a1) {
                    adapter_info(a1, ad, adapter_name_, static_cast<int>(sizeof(adapter_name_)));
                    a1->Release();
                }
                base->Release();
            }
            dxgi_dev->Release();
        }
        if (ad.software() && test_adapter_ != TestAdapter::WarpAsHardware) return reject_software_adapter_locked();

        // Compile pure-INT32 SM5.0 bicubic compute shader
        const char* hlsl = gpu_bicubic_hlsl_source();
        ID3DBlob* blob = nullptr;
        ID3DBlob* err  = nullptr;
        hr = fn_compile(hlsl, std::strlen(hlsl), "gpu_bicubic_cs", nullptr, nullptr,
                        "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &blob, &err);
        if (err) err->Release();
        if (FAILED(hr) || !blob) {
            if (blob) blob->Release();
            return fail_init_locked(4u, hr);
        }
        hr = dev_->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs_);
        blob->Release();
        if (FAILED(hr) || !cs_) {
            return fail_init_locked(5u, hr);
        }

        // Allocate persistent VRAM tile pool (`Texture2DArray<R32_UINT>`, 256 KB per slot)
        // Capped to the adapter's own memory (and stepped down if the allocation fails).
        const int32_t target_mb = resample_pool_cap_mb(cfg_vram_mb_, ad.dedicated_bytes >> 20);
        // D3D11 Texture2DArray ArraySize hardware limit is 2048 slices per array!
        // 2048 slices * 256 KB = 512 MB per array — fits 15 full 4K layers (15 * 135 = 2025 tiles) in 1 single array!!
        int32_t try_slots = std::min<int32_t>(2048, target_mb * 4);
        while (try_slots >= 256) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = 256u;
            td.Height           = 256u;
            td.MipLevels        = 1u;
            td.ArraySize        = static_cast<UINT>(try_slots);
            td.Format           = DXGI_FORMAT_R32_UINT;
            td.SampleDesc.Count = 1u;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
            hr = dev_->CreateTexture2D(&td, nullptr, &tex_pool_);
            if (SUCCEEDED(hr) && tex_pool_) {
                hr = dev_->CreateShaderResourceView(tex_pool_, nullptr, &srv_pool_);
                if (SUCCEEDED(hr) && srv_pool_) {
                    pool_slots_ = try_slots;
                    break;
                }
                tex_pool_->Release();
                tex_pool_ = nullptr;
            }
            try_slots /= 2;
        }
        if (!tex_pool_ || !srv_pool_) {
            return fail_init_locked(6u, hr);
        }

        // Batched staging upload texture: 256 x (256 * 16) = 4 MB (16 tiles per single Map/Unmap!)
        {
            D3D11_TEXTURE2D_DESC utd{};
            utd.Width            = 256u;
            utd.Height           = static_cast<UINT>(256 * kUploadBatchTiles);
            utd.MipLevels        = 1u;
            utd.ArraySize        = 1u;
            utd.Format           = DXGI_FORMAT_R32_UINT;
            utd.SampleDesc.Count = 1u;
            utd.Usage            = D3D11_USAGE_STAGING;
            utd.CPUAccessFlags   = D3D11_CPU_ACCESS_WRITE;
            hr = dev_->CreateTexture2D(&utd, nullptr, &tex_upload_);
            if (FAILED(hr) || !tex_upload_) {
                return fail_init_locked(7u, hr);
            }
        }

        // Exact Keys (a=-1.0) LUT directly from bicubic_weights_lut() (single source of truth!)
        {
            const void* lut_ptr = bicubic_weights_lut();
            D3D11_BUFFER_DESC lbd{ 256u * 16u, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, 0u };
            D3D11_SUBRESOURCE_DATA lsd{ lut_ptr, 0u, 0u };
            hr = dev_->CreateBuffer(&lbd, &lsd, &buf_lut_);
            if (SUCCEEDED(hr) && buf_lut_) {
                D3D11_SHADER_RESOURCE_VIEW_DESC lsrv{};
                lsrv.Format            = DXGI_FORMAT_R32G32B32A32_SINT;
                lsrv.ViewDimension     = D3D11_SRV_DIMENSION_BUFFER;
                lsrv.Buffer.NumElements = 256u;
                hr = dev_->CreateShaderResourceView(buf_lut_, &lsrv, &srv_lut_);
            }
            if (FAILED(hr) || !srv_lut_) {
                return fail_init_locked(8u, hr);
            }
        }

        // Dynamic grid slot buffer (up to 512 ints)
        {
            D3D11_BUFFER_DESC gbd{ static_cast<UINT>(kMaxGridTiles * 4), D3D11_USAGE_DYNAMIC,
                                   D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, 0u };
            hr = dev_->CreateBuffer(&gbd, nullptr, &buf_grid_);
            if (SUCCEEDED(hr) && buf_grid_) {
                D3D11_SHADER_RESOURCE_VIEW_DESC gsrv{};
                gsrv.Format            = DXGI_FORMAT_R32_SINT;
                gsrv.ViewDimension     = D3D11_SRV_DIMENSION_BUFFER;
                gsrv.Buffer.NumElements = static_cast<UINT>(kMaxGridTiles);
                hr = dev_->CreateShaderResourceView(buf_grid_, &gsrv, &srv_grid_);
            }
            if (FAILED(hr) || !srv_grid_) {
                return fail_init_locked(9u, hr);
            }
        }

        // Dynamic constant buffer
        {
            D3D11_BUFFER_DESC cbd{ sizeof(GpuParamsCB), D3D11_USAGE_DYNAMIC,
                                   D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0u, 0u };
            hr = dev_->CreateBuffer(&cbd, nullptr, &buf_cb_);
            if (FAILED(hr) || !buf_cb_) {
                return fail_init_locked(10u, hr);
            }
        }

        // Output UAV + Staging readback buffer (up to 1024x1024 = 4 MB)
        {
            D3D11_BUFFER_DESC obd{ static_cast<UINT>(kMaxOutPx * 4), D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_UNORDERED_ACCESS, 0u,
                                   D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4u };
            hr = dev_->CreateBuffer(&obd, nullptr, &buf_out_);
            if (SUCCEEDED(hr) && buf_out_) {
                hr = dev_->CreateUnorderedAccessView(buf_out_, nullptr, &uav_out_);
            }
            D3D11_BUFFER_DESC sbd = obd;
            sbd.Usage          = D3D11_USAGE_STAGING;
            sbd.BindFlags      = 0u;
            sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (SUCCEEDED(hr)) {
                hr = dev_->CreateBuffer(&sbd, nullptr, &buf_stage_);
            }
            if (FAILED(hr) || !uav_out_ || !buf_stage_) {
                return fail_init_locked(11u, hr);
            }
        }

        try {
            slots_.assign(static_cast<size_t>(pool_slots_), VramTileSlot{});
            te_to_slot_.reserve(static_cast<size_t>(pool_slots_));
        } catch (...) {
            return fail_init_locked(14u, E_OUTOFMEMORY);
        }
        lru_head_ = lru_tail_ = -1;
        free_slot_cursor_ = 0;
        active_pool_used.store(0u, std::memory_order_relaxed);
        return true;
    }

    void release_d3d_locked(bool unload_dlls) noexcept {
        auto safe_rel = [](auto*& p) noexcept { if (p) { p->Release(); p = nullptr; } };
        safe_rel(buf_stage_);
        safe_rel(uav_out_);
        safe_rel(buf_out_);
        safe_rel(buf_cb_);
        safe_rel(srv_grid_);
        safe_rel(buf_grid_);
        safe_rel(srv_lut_);
        safe_rel(buf_lut_);
        safe_rel(tex_upload_);
        safe_rel(srv_pool_);
        safe_rel(tex_pool_);
        safe_rel(cs_);
        if (ctx_) {
            ctx_->ClearState();
            ctx_->Flush();
        }
        if (dev_) {
            IDXGIDevice3* dxgi3 = nullptr;
            if (SUCCEEDED(dev_->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgi3))) && dxgi3) {
                dxgi3->Trim();
                dxgi3->Release();
            }
        }
        safe_rel(ctx_);
        safe_rel(dev_);
        slots_.clear();
        te_to_slot_.clear();
        pool_slots_ = 0;
        active_pool_slots.store(0u, std::memory_order_relaxed);
        active_pool_used.store(0u, std::memory_order_relaxed);
        initialized_ = false;
        initialized_atomic_.store(false, std::memory_order_release);
        if (unload_dlls) {
            if (h_d3dcompiler_) { FreeLibrary(h_d3dcompiler_); h_d3dcompiler_ = nullptr; }
            if (h_dxgi_)        { FreeLibrary(h_dxgi_);        h_dxgi_        = nullptr; }
            if (h_d3d11_)       { FreeLibrary(h_d3d11_);       h_d3d11_       = nullptr; }
        }
    }

    std::mutex                           mtx_;
    std::mutex                           prewarm_mtx_;
    std::thread                          prewarm_thread_;
    std::atomic<bool>                    prewarm_running_{false};
    std::atomic<bool>                    shutting_down_{false};
    std::atomic<bool>                    process_detaching_{false};
    std::atomic<bool>                    initialized_atomic_{false};
    std::atomic<uint64_t>                last_active_ms_{0ULL};
    std::atomic<bool>                    session_thrash_bypass_{false};
    std::atomic<bool>                    permanently_disabled_{false};
    std::atomic<uint64_t>                retry_at_ms_{0ULL};   // no new device before this tick (0 = any time)
    uint32_t                             fault_streak_        = 0u;
    TestAdapter                          test_adapter_        = TestAdapter::None;
    bool                                 test_corrupt_        = false;
    bool                                 test_fail_ring_alloc_ = false;
    bool                                 initialized_         = false;
    uint64_t                             sess_dispatches_     = 0;
    uint64_t                             sess_ring_hits_      = 0;
    uint64_t                             sess_vram_hits_      = 0;
    uint64_t                             sess_vram_uploads_   = 0;
    uint64_t                             sess_vram_evictions_ = 0;
    int32_t                              cfg_adapter_idx_     = -1;
    int32_t                              cfg_vram_mb_         = 512; // 2048 slices max in 1 D3D11 Texture2DArray = 512 MB!
    int32_t                              pool_slots_          = 0;
    int32_t                              free_slot_cursor_    = 0;
    int32_t                              lru_head_            = -1;
    int32_t                              lru_tail_            = -1;
    uint64_t                             current_dispatch_seq_ = 1u;
    uint64_t                             ring_tick_           = 0u;
    char                                 adapter_name_[128]{};

    HMODULE                              h_d3d11_             = nullptr;
    HMODULE                              h_dxgi_              = nullptr;
    HMODULE                              h_d3dcompiler_       = nullptr;
    ID3D11Device*                        dev_                 = nullptr;
    ID3D11DeviceContext*                 ctx_                 = nullptr;
    ID3D11ComputeShader*                 cs_                  = nullptr;
    ID3D11Texture2D*                     tex_pool_            = nullptr;
    ID3D11ShaderResourceView*            srv_pool_            = nullptr;
    ID3D11Texture2D*                     tex_upload_          = nullptr;
    ID3D11Buffer*                        buf_lut_             = nullptr;
    ID3D11ShaderResourceView*            srv_lut_             = nullptr;
    ID3D11Buffer*                        buf_grid_            = nullptr;
    ID3D11ShaderResourceView*            srv_grid_            = nullptr;
    ID3D11Buffer*                        buf_cb_              = nullptr;
    ID3D11Buffer*                        buf_out_             = nullptr;
    ID3D11UnorderedAccessView*           uav_out_             = nullptr;
    ID3D11Buffer*                        buf_stage_           = nullptr;

    std::vector<VramTileSlot>            slots_;
    std::unordered_map<const void*, int32_t> te_to_slot_;
    std::vector<UsedTileStamp>           tmp_used_tiles_;
    DecodedLayerSlot                     ring_[kRingSlots]{};
};

} // namespace csp_turbo
