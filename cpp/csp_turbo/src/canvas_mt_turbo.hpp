#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "pw_block_render.hpp"
#include "turbo_renderer.hpp"
#include "worker_pool.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace csp_turbo {

namespace tile_fill_avx2 {
inline void blend_solid_rgbx_rect_avx2(
    uint8_t* dst_rgb,
    int32_t  rgb_stride,
    uint8_t* dst_a,
    int32_t  a_stride,
    int32_t  w,
    int32_t  h,
    uint8_t  r,
    uint8_t  g,
    uint8_t  b,
    uint8_t  a
) noexcept;
} // namespace tile_fill_avx2

// ============================================================================
// CANVAS ZOOM/PAN MULTI-CORE & OVERLAY TURBO ENGINES (v3.5.1 + v3.5.2)
//
// Targets the top measured UI-thread bottlenecks from live 3413x1920@165Hz
// zoom/pan profiles (combined ~80% of UI thread CPU time!):
//   - Engine 39: Parallel Disjoint-Band PWOffscreen::ClearRect      (0x1433CE280, 24.7%)
//   - Engine 40: Fast Tile-Coherent Overlay DrawPixel (blend+solid) (0x141AE6B10, 20.6%)
//   - Engine 41: Parallel Disjoint-Band PWOffscreen::CompositeRect  (0x1433CEEF0, 16.6%)
//   - Engine 42: Parallel Disjoint-Band PWOffscreen::FillRect       (0x1433D5160,  5.5%)
//   - Engine 43: Cached-Vtable PropertyBag::GetInt32                (0x1405E34A0,  7.3%)
//   - Engine 44: Parallel Disjoint-Band PWOffscreen::CopyRectSimple (0x1433D07C0,  4.9%)
//   - Engine 45: Inline Tile-Coherent Overlay DrawLine              (0x141AE4730, ~20% total)
//
// Thread-Safety Proof (verified via disassembly of CLIPStudioPaint.exe):
//   - PWOffscreen::LockRect (0x1433C5930) protects its lock vector [off+0x118..0x120]
//     with mutex [off+0x130] and permits concurrent write locks on DISJOINT rects.
//   - Each 256x256 PWTile is an independent 72-byte slot in [off+0x100].
//   - Splitting vertical ranges strictly on exact tile_h (256px) boundaries ensures
//     ZERO shared tiles between worker bands and 100% bit-exact parity across ALL
//     pixel formats (RGB/CMYK/Gray/Mono, 8/16/32-bit, sparse tiles, alpha modes).
// ============================================================================

using PWOffClearRectFn = int32_t(__fastcall*)(
    void*          offscreen,
    const int32_t* rect,
    int32_t        use_default_alpha
);

using PWOffFillRectFn = int32_t(__fastcall*)(
    void*          offscreen,
    const int32_t* rect,
    const void*    rgb_color,
    const void*    alpha_color
);

using PWOffCompositeRectFn = int32_t(__fastcall*)(
    void*       dst_off,
    int32_t     dst_x,
    int32_t     dst_y,
    int32_t     w,
    int32_t     h,
    void*       src_off,
    int32_t     src_x,
    int32_t     src_y,
    int32_t     blend_mode,
    int32_t     opacity,
    int32_t     flags,
    int32_t     use_color,
    const void* color_ptr,
    int32_t     use_mask,
    const void* mask_ptr
);

using PWOffCopyRectSimpleFn = int32_t(__fastcall*)(
    void*    dst_off,
    int32_t  dst_x,
    int32_t  dst_y,
    int32_t  w,
    int32_t  h,
    void*    src_off,
    int32_t  src_x,
    int32_t  src_y,
    uint32_t copy_flags
);

using DrawOverlayPixelFn = void(__fastcall*)(
    void*          tile_acc,
    int32_t        x,
    int32_t        y,
    int32_t        thickness,
    int32_t        step_x,
    int32_t        step_y,
    const int32_t* clip_rc,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color,
    int32_t        use_alpha_blend
);

// Engine 48 (v3.5.8 / v3.7.1): AVX2 Tile SubRect & Full-Tile Fill/Blend
// Verified 4-arg ABI on 5.2.1.0 (0x1434AD070): (tile, rect, color, alpha) — NO 5th arg!
using FillTileSubRectFn = void(__fastcall*)(
    uint8_t*        tile,
    const int32_t*  rect,
    const uint32_t* color,
    const uint32_t* alpha
);

using FillTileFullFn = void(__fastcall*)(
    uint8_t*        tile,
    const uint32_t* color,
    const uint32_t* alpha
);

using DrawOverlayLineFn = void(__fastcall*)(
    void*          canvas_ctx,
    void*          tile_acc,
    const double*  pt0,
    const double*  pt1,
    const int32_t* clip_rc,
    int32_t        thickness,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color
);

using DrawOverlayIntLineFn = void(__fastcall*)(
    void*          canvas_ctx,
    void*          tile_acc,
    uint64_t       pt0_xy,
    uint64_t       pt1_xy,
    const int32_t* clip_rc,
    int32_t        thickness,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color
);

using PropBagGetInt32Fn = int32_t(__fastcall*)(
    const void* bag,
    int32_t     key,
    int32_t*    out_val
);

// Split [y0, y1) into up to max_bands non-overlapping horizontal bands whose
// interior split points fall strictly on exact multiples of tile_h (typically 256).
// Guarantees zero shared PWTile rows between any two bands!
inline int32_t split_tile_aligned_bands(
    int32_t  y0,
    int32_t  y1,
    int32_t  tile_h,
    int32_t  max_bands,
    int32_t* out_y0,
    int32_t* out_y1
) noexcept {
    if (y0 >= y1 || tile_h <= 0 || max_bands <= 0 || !out_y0 || !out_y1) return 0;
    const int32_t first_row = y0 / tile_h;
    const int32_t last_row  = (y1 - 1) / tile_h;
    const int32_t num_rows  = last_row - first_row + 1;
    if (num_rows <= 1 || max_bands == 1) {
        out_y0[0] = y0;
        out_y1[0] = y1;
        return 1;
    }

    const int32_t bands = (num_rows < max_bands) ? num_rows : max_bands;
    int32_t count = 0;
    for (int32_t b = 0; b < bands; ++b) {
        const int32_t r0 = first_row + (b * num_rows) / bands;
        const int32_t r1 = first_row + ((b + 1) * num_rows) / bands;
        if (r1 <= r0) continue;
        const int32_t by0 = (b == 0) ? y0 : (r0 * tile_h);
        const int32_t by1 = (b == bands - 1) ? y1 : (r1 * tile_h);
        if (by1 > by0) {
            out_y0[count] = by0;
            out_y1[count] = by1;
            ++count;
        }
    }
    return count;
}

// Verified exact PWTileCursor layout at (tile_acc + 0x38) from CLIPStudioPaint.exe:
//   0x14341CBE7..0x14341CC45 (PWTileCursor::MoveTo fast path)
//   0x14341AC20..0x14341AD8E (PWTileCursor::SetPixel alpha blend)
//   0x14341CDA0..0x14341CCD4 (PWTileCursor::SetPixel solid opaque)
struct PWTileCursorView {
    uint8_t  pad00[0x08];
    int32_t  cur_x;         // +0x08
    int32_t  cur_y;         // +0x0C
    int32_t  tile_idx;      // +0x10
    int32_t  pad14;         // +0x14
    uint8_t* tile_base;     // +0x18 (nullptr if unallocated)
    uint8_t* cur_alpha_ptr; // +0x20
    uint8_t* cur_rgb_ptr;   // +0x28
    uint8_t* read_scratch;  // +0x30
    int32_t  tile_x0;       // +0x38
    int32_t  tile_y0;       // +0x3C
    int32_t  tile_x1;       // +0x40
    int32_t  tile_y1;       // +0x44
    uint32_t fmt_flags;     // +0x48 (bit0=alpha, 0x20=RGB)
    int32_t  bpc;           // +0x4C (1=8-bit, 2=16-bit, 4=32-bit)
    uint8_t  pad50[0x08];
    int32_t  rgb_offset;    // +0x58
    int32_t  rgb_bpp;       // +0x5C (4 for RGBX)
    int32_t  rgb_stride;    // +0x60
    int32_t  alpha_bpp;     // +0x64 (1 for 8-bit alpha)
    int32_t  alpha_stride;  // +0x68
};
static_assert(offsetof(PWTileCursorView, tile_base)     == 0x18, "tile_base offset");
static_assert(offsetof(PWTileCursorView, cur_alpha_ptr) == 0x20, "cur_alpha_ptr offset");
static_assert(offsetof(PWTileCursorView, cur_rgb_ptr)   == 0x28, "cur_rgb_ptr offset");
static_assert(offsetof(PWTileCursorView, tile_x0)       == 0x38, "tile_x0 offset");
static_assert(offsetof(PWTileCursorView, fmt_flags)     == 0x48, "fmt_flags offset");
static_assert(offsetof(PWTileCursorView, bpc)           == 0x4C, "bpc offset");
static_assert(offsetof(PWTileCursorView, rgb_offset)    == 0x58, "rgb_offset offset");
static_assert(offsetof(PWTileCursorView, alpha_stride)  == 0x68, "alpha_stride offset");

// Exact match to 0x141AE480E..0x141AE4835 / 0x141AE4944..0x141AE497D rounding
inline int32_t csp_line_floor_eps(double v) noexcept {
    constexpr double kEpsPos = 1e-8;
    constexpr double kEpsNeg = 0.99999999;
    return (v < 0.0) ? static_cast<int32_t>(v - kEpsNeg) : static_cast<int32_t>(v + kEpsPos);
}

// Exact match to 0x141AE417E..0x141AE41F1 rounding ([0x144434698] = 0.50000001)
inline int32_t csp_int_line_round(double v) noexcept {
    constexpr double kHalfEps = 0.50000001;
    return (v < 0.0) ? static_cast<int32_t>(v - kHalfEps) : static_cast<int32_t>(v + kHalfEps);
}

// AVX2 Non-Temporal fill (zero RFO cacheline loads -> 2x lower DRAM traffic + preserves L2/L3!).
// Returns true if _mm256_stream_si256 was used (caller must emit _mm_sfence() after the band).
inline bool memset_nt_avx2(void* dst, uint8_t val, size_t n) noexcept {
    if (!dst || n == 0) return false;
    // v3.7.2: Keep hot <=4 MB tiles in L2/L3 cache (NT-stream only >=4 MB so compositor never stalls on DRAM!)
    if (n < (4u * 1024u * 1024u)) {
        std::memset(dst, val, n);
        return false;
    }
    auto* p = reinterpret_cast<uint8_t*>(dst);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    const size_t head = (32u - (addr & 31u)) & 31u;
    if (head > 0) {
        std::memset(p, val, head);
        p += head;
        n -= head;
    }
    const __m256i v = _mm256_set1_epi8(static_cast<char>(val));
    while (n >= 128u) {
        _mm256_stream_si256(reinterpret_cast<__m256i*>(p +  0), v);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(p + 32), v);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(p + 64), v);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(p + 96), v);
        p += 128u;
        n -= 128u;
    }
    while (n >= 32u) {
        _mm256_stream_si256(reinterpret_cast<__m256i*>(p), v);
        p += 32u;
        n -= 32u;
    }
    if (n > 0) {
        std::memset(p, val, n);
    }
    return true;
}

// Inline 128B-unrolled AVX2 2D byte-row copy (zero CRT memcpy call / per-row stride getter overhead!)
inline void copy_rect_rows_avx2(
    uint8_t* __restrict       dst,
    int32_t                   dst_stride,
    const uint8_t* __restrict src,
    int32_t                   src_stride,
    int32_t                   row_bytes,
    int32_t                   rows
) noexcept {
    if (!dst || !src || row_bytes <= 0 || rows <= 0) return;
    if (dst_stride == row_bytes && src_stride == row_bytes) {
        size_t n = static_cast<size_t>(row_bytes) * static_cast<size_t>(rows);
        uint8_t* d = dst;
        const uint8_t* s = src;
        while (n >= 128u) {
            const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s +  0));
            const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
            const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
            const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d +  0), v0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), v3);
            s += 128u;
            d += 128u;
            n -= 128u;
        }
        while (n >= 32u) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s)));
            s += 32u;
            d += 32u;
            n -= 32u;
        }
        if (n > 0) std::memcpy(d, s, n);
        return;
    }
    const int32_t w128 = row_bytes & ~127;
    const int32_t w32  = row_bytes & ~31;
    const int32_t rem  = row_bytes - w32;
    for (int32_t r = 0; r < rows; ++r) {
        int32_t x = 0;
        for (; x < w128; x += 128) {
            const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x +  0));
            const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x + 32));
            const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x + 64));
            const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x + 96));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x +  0), v0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 32), v1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 64), v2);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 96), v3);
        }
        for (; x < w32; x += 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x)));
        }
        if (rem > 0) {
            int32_t tx = w32;
            if (rem >= 16) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + tx), _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + tx)));
                tx += 16;
            }
            if (row_bytes - tx >= 8) {
                uint64_t v8; std::memcpy(&v8, src + tx, 8); std::memcpy(dst + tx, &v8, 8);
                tx += 8;
            }
            if (row_bytes - tx >= 4) {
                uint32_t v4; std::memcpy(&v4, src + tx, 4); std::memcpy(dst + tx, &v4, 4);
                tx += 4;
            }
            while (tx < row_bytes) { dst[tx] = src[tx]; ++tx; }
        }
        dst += dst_stride;
        src += src_stride;
    }
}

inline void fill_rect_rows_avx2(
    uint8_t* __restrict dst,
    int32_t             dst_stride,
    uint8_t             byte_val,
    int32_t             row_bytes,
    int32_t             rows
) noexcept {
    if (!dst || row_bytes <= 0 || rows <= 0) return;
    if (dst_stride == row_bytes) {
        std::memset(dst, byte_val, static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
        return;
    }
    const __m256i vv = _mm256_set1_epi8(static_cast<char>(byte_val));
    const int32_t w128 = row_bytes & ~127;
    const int32_t w32  = row_bytes & ~31;
    const int32_t rem  = row_bytes - w32;
    for (int32_t r = 0; r < rows; ++r) {
        int32_t x = 0;
        for (; x < w128; x += 128) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x +  0), vv);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 32), vv);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 64), vv);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x + 96), vv);
        }
        for (; x < w32; x += 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), vv);
        }
        if (rem > 0) std::memset(dst + w32, byte_val, static_cast<size_t>(rem));
        dst += dst_stride;
    }
}

// v3.7.41: Read-only L3-hot AVX2 uniform-byte checker (128B/iter, early-out on first mismatch).
// Used by Engine 39v3/42v2 to avoid dirtying cachelines & triggering DDR5 writebacks on already-clean tiles!
inline bool is_all_byte_avx2(const uint8_t* ptr, uint8_t val, size_t n) noexcept {
    if (!ptr || n == 0) return true;
    const __m256i vv = _mm256_set1_epi8(static_cast<char>(val));
    size_t i = 0;
    while (i + 128u <= n) {
        const __m256i c0 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i +  0)), vv);
        const __m256i c1 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i + 32)), vv);
        const __m256i c2 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i + 64)), vv);
        const __m256i c3 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i + 96)), vv);
        const __m256i all = _mm256_and_si256(_mm256_and_si256(c0, c1), _mm256_and_si256(c2, c3));
        if (_mm256_movemask_epi8(all) != -1) return false;
        i += 128u;
    }
    while (i + 32u <= n) {
        const __m256i c = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i)), vv);
        if (_mm256_movemask_epi8(c) != -1) return false;
        i += 32u;
    }
    for (; i < n; ++i) {
        if (ptr[i] != val) return false;
    }
    return true;
}

inline bool is_all_byte_rect_avx2(
    const uint8_t* ptr, int32_t stride, uint8_t val, int32_t row_bytes, int32_t rows
) noexcept {
    if (!ptr || row_bytes <= 0 || rows <= 0) return true;
    if (stride == row_bytes) {
        return is_all_byte_avx2(ptr, val, static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
    }
    for (int32_t r = 0; r < rows; ++r) {
        if (!is_all_byte_avx2(ptr + static_cast<ptrdiff_t>(r) * stride, val, static_cast<size_t>(row_bytes))) {
            return false;
        }
    }
    return true;
}

// Read-only AVX2 checker for 32-bit pixel rects under mask (0xFFFFFFFF for full overwrite, 0x00FFFFFF for BGR-only).
inline bool is_all_u32_rect_avx2(
    const uint8_t* ptr, int32_t stride, uint32_t expected, uint32_t mask, int32_t width_px, int32_t rows
) noexcept {
    if (!ptr || width_px <= 0 || rows <= 0) return true;
    const uint32_t exp_m = expected & mask;
    const __m256i v_exp  = _mm256_set1_epi32(static_cast<int>(exp_m));
    const __m256i v_msk  = _mm256_set1_epi32(static_cast<int>(mask));
    const bool full_mask = (mask == 0xFFFFFFFFu);

    auto check_span = [&](const uint32_t* p, size_t cnt) noexcept -> bool {
        size_t i = 0;
        if (full_mask) {
            while (i + 32u <= cnt) {
                const __m256i c0 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i +  0)), v_exp);
                const __m256i c1 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i +  8)), v_exp);
                const __m256i c2 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 16)), v_exp);
                const __m256i c3 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 24)), v_exp);
                const __m256i all = _mm256_and_si256(_mm256_and_si256(c0, c1), _mm256_and_si256(c2, c3));
                if (_mm256_movemask_epi8(all) != -1) return false;
                i += 32u;
            }
            while (i + 8u <= cnt) {
                const __m256i c = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), v_exp);
                if (_mm256_movemask_epi8(c) != -1) return false;
                i += 8u;
            }
        } else {
            while (i + 32u <= cnt) {
                const __m256i c0 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i +  0)), v_msk), v_exp);
                const __m256i c1 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i +  8)), v_msk), v_exp);
                const __m256i c2 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 16)), v_msk), v_exp);
                const __m256i c3 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 24)), v_msk), v_exp);
                const __m256i all = _mm256_and_si256(_mm256_and_si256(c0, c1), _mm256_and_si256(c2, c3));
                if (_mm256_movemask_epi8(all) != -1) return false;
                i += 32u;
            }
            while (i + 8u <= cnt) {
                const __m256i c = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), v_msk), v_exp);
                if (_mm256_movemask_epi8(c) != -1) return false;
                i += 8u;
            }
        }
        for (; i < cnt; ++i) {
            if ((p[i] & mask) != exp_m) return false;
        }
        return true;
    };

    if (stride == width_px * 4) {
        return check_span(reinterpret_cast<const uint32_t*>(ptr), static_cast<size_t>(width_px) * static_cast<size_t>(rows));
    }
    for (int32_t r = 0; r < rows; ++r) {
        if (!check_span(reinterpret_cast<const uint32_t*>(ptr + static_cast<ptrdiff_t>(r) * stride), static_cast<size_t>(width_px))) {
            return false;
        }
    }
    return true;
}

// Read-only AVX2 tight non-zero row-span finder for 8-bit alpha tiles (Engine 41v2 sparse composite!).
// Returns false iff ALL w*h bytes are 0; otherwise sets [out_first .. out_last] inclusive.
inline bool find_nonzero_alpha_row_span_avx2(
    const uint8_t* alpha, int32_t stride, int32_t w, int32_t h,
    int32_t& out_first, int32_t& out_last
) noexcept {
    if (!alpha || w <= 0 || h <= 0) return false;
    auto row_is_zero = [&](const uint8_t* row) noexcept -> bool {
        int32_t x = 0;
        const int32_t w128 = w & ~127;
        for (; x < w128; x += 128) {
            const __m256i o01 = _mm256_or_si256(
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x +  0)),
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x + 32)));
            const __m256i o23 = _mm256_or_si256(
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x + 64)),
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x + 96)));
            if (!_mm256_testz_si256(_mm256_or_si256(o01, o23), _mm256_or_si256(o01, o23))) return false;
        }
        const int32_t w32 = w & ~31;
        for (; x < w32; x += 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
            if (!_mm256_testz_si256(v, v)) return false;
        }
        uint8_t acc = 0;
        for (; x < w; ++x) acc |= row[x];
        return acc == 0u;
    };

    int32_t first = -1;
    for (int32_t r = 0; r < h; ++r) {
        if (!row_is_zero(alpha + static_cast<ptrdiff_t>(r) * stride)) {
            first = r;
            break;
        }
    }
    if (first < 0) return false;

    int32_t last = first;
    for (int32_t r = h - 1; r > first; --r) {
        if (!row_is_zero(alpha + static_cast<ptrdiff_t>(r) * stride)) {
            last = r;
            break;
        }
    }
    out_first = first;
    out_last  = last;
    return true;
}

inline void fill_u32_rows_avx2(
    uint8_t* __restrict dst, int32_t stride, uint32_t px32, bool preserve_x, int32_t width_px, int32_t rows
) noexcept {
    if (!dst || width_px <= 0 || rows <= 0) return;
    if (!preserve_x) {
        const __m256i vv = _mm256_set1_epi32(static_cast<int>(px32));
        if (stride == width_px * 4) {
            auto* d = reinterpret_cast<uint32_t*>(dst);
            size_t n = static_cast<size_t>(width_px) * static_cast<size_t>(rows);
            size_t i = 0;
            while (i + 32u <= n) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i +  0), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i +  8), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i + 16), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i + 24), vv);
                i += 32u;
            }
            while (i + 8u <= n) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i), vv);
                i += 8u;
            }
            for (; i < n; ++i) d[i] = px32;
            return;
        }
        for (int32_t r = 0; r < rows; ++r) {
            auto* d = reinterpret_cast<uint32_t*>(dst + static_cast<ptrdiff_t>(r) * stride);
            int32_t x = 0;
            for (; x + 32 <= width_px; x += 32) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x +  0), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x +  8), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 16), vv);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 24), vv);
            }
            for (; x + 8 <= width_px; x += 8) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x), vv);
            }
            for (; x < width_px; ++x) d[x] = px32;
        }
        return;
    }

    const uint32_t bgr   = px32 & 0x00FFFFFFu;
    const __m256i v_bgr  = _mm256_set1_epi32(static_cast<int>(bgr));
    const __m256i mask_x = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    for (int32_t r = 0; r < rows; ++r) {
        auto* d = reinterpret_cast<uint32_t*>(dst + static_cast<ptrdiff_t>(r) * stride);
        int32_t x = 0;
        for (; x + 8 <= width_px; x += 8) {
            const __m256i cur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x));
            const __m256i out = _mm256_or_si256(v_bgr, _mm256_and_si256(cur, mask_x));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x), out);
        }
        for (; x < width_px; ++x) {
            d[x] = (d[x] & 0xFF000000u) | bgr;
        }
    }
}

// Bit-exact match to 0x14341AC20..0x14341AD8E (PWTileCursor::SetPixel for bpc == 1, use_alpha_blend != 0)
inline void blend_overlay_pixel_u8(
    uint8_t* rgb_px,
    uint8_t* alpha_px,
    uint8_t  r,
    uint8_t  g,
    uint8_t  b,
    uint8_t  a
) noexcept {
    if (a == 0xFFu) {
        rgb_px[0] = b;
        rgb_px[1] = g;
        rgb_px[2] = r;
        *alpha_px = 0xFFu;
    } else if (a != 0u) {
        const uint32_t inv = 255u - static_cast<uint32_t>(a);
        const uint32_t ua  = static_cast<uint32_t>(a);
        rgb_px[2] = static_cast<uint8_t>((static_cast<uint32_t>(rgb_px[2]) * inv + static_cast<uint32_t>(r) * ua) / 255u);
        rgb_px[1] = static_cast<uint8_t>((static_cast<uint32_t>(rgb_px[1]) * inv + static_cast<uint32_t>(g) * ua) / 255u);
        rgb_px[0] = static_cast<uint8_t>((static_cast<uint32_t>(rgb_px[0]) * inv + static_cast<uint32_t>(b) * ua) / 255u);
        *alpha_px = 0xFFu;
    }
}

// Bit-exact match to 0x14341CDA0 -> 0x14341CCA0 (PWTileCursor::SetPixel solid opaque, use_alpha_blend == 0)
inline void write_overlay_pixel_solid_u8(
    uint8_t* rgb_px,
    uint8_t* alpha_px,
    uint32_t bgra_ff
) noexcept {
    std::memcpy(rgb_px, &bgra_ff, 4);
    *alpha_px = 0xFFu;
}

// Exact MSVC std::map<int32_t, boost::any> node layout verified at 0x1405E34B2..0x1405E355B
struct PropBagIntMapNode {
    PropBagIntMapNode* left;    // +0x00
    PropBagIntMapNode* parent;  // +0x08 (head->parent is root)
    PropBagIntMapNode* right;   // +0x10
    uint8_t            color;   // +0x18
    uint8_t            is_nil;  // +0x19
    uint8_t            pad1A[6];
    int32_t            key;     // +0x20
    uint32_t           pad24;
    void*              holder;  // +0x28 (boost::any::placeholder*)
};
static_assert(offsetof(PropBagIntMapNode, is_nil) == 0x19, "is_nil offset");
static_assert(offsetof(PropBagIntMapNode, key)    == 0x20, "key offset");
static_assert(offsetof(PropBagIntMapNode, holder) == 0x28, "holder offset");

class CanvasMtTurboEngine {
public:
    static constexpr int32_t kMaxBands = 12;

    void init(uint8_t* exe_base) noexcept {
        if (!exe_base) return;
        // Zero-RVA inline field getters + CspSymbolTable-resolved native APIs
        fn_get_w_         = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x60); };
        fn_get_h_         = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x64); };
        fn_get_tile_w_    = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC0); };
        fn_get_tile_h_    = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC4); };
        fn_get_fmt_       = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x98); };
        fn_get_def_alpha_ = g_sym_table.helper_fn<OffIntFn>("PWOffscreen::GetDefaultAlpha");
        fn_is_tile_alloc_ = g_sym_table.helper_fn<OffTileAllocFn>("PWOffscreen::IsTileAllocated");
        fn_acc_ctor_      = g_sym_table.helper_fn<AccCtorFn>("TileAcc::Ctor");
        fn_acc_dtor_      = g_sym_table.helper_fn<AccDtorFn>("TileAcc::Dtor");
        fn_acc_lock_      = g_sym_table.helper_fn<AccLockFn>("TileAcc::LockRect");
        fn_move_to_       = g_sym_table.helper_fn<TileAccMoveFn>("TileAcc::Seek");
        fn_acc_alpha_     = +[](void* a) -> uint8_t* { return *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58); };
        fn_acc_rgb_       = +[](void* a) -> uint8_t* { return *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60); };
        fn_acc_astr_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0); };
        fn_acc_rstr_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x98); };
        fn_acc_fmt_       = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x80); };
        fn_acc_abpp_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C); };
        fn_acc_rbpp_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x94); };
        fn_clip_line_     = g_sym_table.helper_fn<ClipLineFn>("Overlay::ClipLine");
    }

    // Check [offscreen + 0x118] == [offscreen + 0x120] (LockEntry vector empty -> no active locks!)
    static inline bool offscreen_has_no_locks(const void* off) noexcept {
        const auto* p = reinterpret_cast<const uint8_t*>(off);
        const void* beg = *reinterpret_cast<void* const*>(p + 0x118);
        const void* end = *reinterpret_cast<void* const*>(p + 0x120);
        return beg == end;
    }

    // ------------------------------------------------------------------------
    // ENGINE 39v4 (v3.7.47): O(1) TileCleanClearTable + Lazy-Lock AVX2 PWOffscreen::ClearRect
    // Checks lock-free TileCleanClearTable (linearized with TileEntry::UnlockWrite) BEFORE
    // locking tiles or waking workers! Skips 90%+ of Zoom/Rotate overlay ClearRect memsets
    // in 5ns/tile (0.0003ms vs 19.2MB memset -> eliminates 13.3% Zoom / 10.4% Rotate WM_PAINT!).
    // ------------------------------------------------------------------------
    template <typename PoolT>
    int32_t clear_rect_mt(
        PWOffClearRectFn orig,
        void*            offscreen,
        const int32_t*   rect,
        int32_t          use_default_alpha,
        PoolT&           pool,
        uint32_t         max_threads,
        TurboStats&      stats,
        bool             track,
        bool             prefer_inline = false
    ) const noexcept {
        if (!offscreen || !rect || !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ ||
            !fn_get_def_alpha_ || !fn_is_tile_alloc_ || !fn_acc_ctor_ || !fn_acc_dtor_ ||
            !fn_acc_lock_ || !fn_move_to_ || !fn_acc_alpha_ || !fn_acc_rgb_ ||
            !fn_acc_astr_ || !fn_acc_rstr_ || !fn_acc_fmt_ || !fn_acc_abpp_ || !fn_acc_rbpp_ ||
            g_in_parallel_for || !offscreen_has_no_locks(offscreen)) {
            return orig(offscreen, rect, use_default_alpha);
        }

        const int32_t ow = fn_get_w_(offscreen);
        const int32_t oh = fn_get_h_(offscreen);
        const int32_t x0 = std::max<int32_t>(0, rect[0]);
        const int32_t y0 = std::max<int32_t>(0, rect[1]);
        const int32_t x1 = std::min<int32_t>(ow, rect[2]);
        const int32_t y1 = std::min<int32_t>(oh, rect[3]);
        const int32_t cw = x1 - x0;
        const int32_t ch = y1 - y0;
        if (cw <= 0 || ch <= 0) return 1;

        const int32_t tile_w = fn_get_tile_w_(offscreen);
        const int32_t tile_h = fn_get_tile_h_(offscreen);
        const int64_t area   = static_cast<int64_t>(cw) * static_cast<int64_t>(ch);
        const int64_t min_area = prefer_inline ? 786432LL : 524288LL;
        if (tile_w < 64 || tile_h < 64 || ch <= tile_h || area < min_area) {
            return orig(offscreen, rect, use_default_alpha);
        }

        const int32_t def_alpha    = fn_get_def_alpha_(offscreen);
        const uint8_t fill_alpha   = (use_default_alpha != 0) ? static_cast<uint8_t>(def_alpha & 0xFF) : 0u;
        const bool    skip_unalloc = (use_default_alpha != 0) ? true : (def_alpha == 0);
        const uint32_t off_fmt     = fn_get_fmt_ ? static_cast<uint32_t>(fn_get_fmt_(offscreen)) : 0u;
        const uint8_t req_clean_fl = ((off_fmt & 0x01u) ? 1u : 0u) | ((off_fmt & 0x70u) ? 2u : 0u);
        const int32_t off_bpc      = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(offscreen) + 0x9C);
        const bool    can_track_clean = (off_bpc == 1 && req_clean_fl != 0u);

        // O(1) Pre-Scan: count actually dirty tiles before waking workers or locking anything!
        int32_t dirty_tiles = 0;
        uint64_t prescan_clean_skips = 0;
        const int32_t p_tx0 = x0 / tile_w;
        const int32_t p_tx1 = (x1 - 1) / tile_w;
        const int32_t p_ty0 = y0 / tile_h;
        const int32_t p_ty1 = (y1 - 1) / tile_h;
        for (int32_t ty = p_ty0; ty <= p_ty1; ++ty) {
            const int32_t iy0 = std::max<int32_t>(y0, ty * tile_h);
            const int32_t iy1 = std::min<int32_t>(y1, (ty + 1) * tile_h);
            const int32_t rh  = iy1 - iy0;
            if (rh <= 0) continue;
            for (int32_t tx = p_tx0; tx <= p_tx1; ++tx) {
                const int32_t ix0 = std::max<int32_t>(x0, tx * tile_w);
                const int32_t ix1 = std::min<int32_t>(x1, (tx + 1) * tile_w);
                const int32_t rw  = ix1 - ix0;
                if (rw <= 0) continue;
                uint8_t* te = get_tile_entry_inline(offscreen, ix0, iy0);
                const uintptr_t tb_ptr = te ? *reinterpret_cast<const uintptr_t*>(te + 0x38) : 0u;
                if (tb_ptr == 0u) {
                    if (skip_unalloc) continue;
                    ++dirty_tiles;
                    continue;
                }
                if (can_track_clean) {
                    const uintptr_t tb_ctrl = *reinterpret_cast<const uintptr_t*>(te + 0x40);
                    if (g_tile_clean_table.is_clean(te, tb_ptr, tb_ctrl, fill_alpha, req_clean_fl)) {
                        ++prescan_clean_skips;
                        continue;
                    }
                }
                ++dirty_tiles;
            }
        }
        if (dirty_tiles == 0) {
            if (prescan_clean_skips > 0) {
                g_tile_clean_table.clear_skips.fetch_add(prescan_clean_skips, std::memory_order_relaxed);
            }
            if (track) {
                stats.clear_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
            }
            return 1;
        }

        const bool want_mt = (max_threads > 1 && dirty_tiles >= 6 && ch > tile_h && area >= min_area);

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        int32_t nb = 1;
        if (want_mt) {
            const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
            nb = split_tile_aligned_bands(y0, y1, tile_h, req_bands, by0, by1);
            if (nb < 1) { by0[0] = y0; by1[0] = y1; nb = 1; }
        } else {
            by0[0] = y0;
            by1[0] = y1;
        }

        struct ClearNtCtx {
            const CanvasMtTurboEngine* self;
            void*                      offscreen;
            int32_t                    ow, oh;
            int32_t                    x0, x1;
            int32_t                    tile_w, tile_h;
            uint8_t                    fill_alpha;
            uint8_t                    req_clean_fl;
            bool                       skip_unalloc;
            bool                       can_track_clean;
            const int32_t*             by0;
            const int32_t*             by1;
            std::atomic<uint32_t>      fail_mask{0};
            std::atomic<uint64_t>      nt_tiles{0};
            std::atomic<uint64_t>      clean_skips{0};
        } ctx{ this, offscreen, ow, oh, x0, x1, tile_w, tile_h, fill_alpha, req_clean_fl,
               skip_unalloc, can_track_clean, by0, by1 };

        auto run_clear_band = [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<ClearNtCtx*>(p);
            const auto* s = c->self;
            const int32_t band_y0 = c->by0[idx];
            const int32_t band_y1 = c->by1[idx];
            const int32_t lock_rc[4] = { c->x0, band_y0, c->x1, band_y1 };

            const int32_t tx_first = c->x0 / c->tile_w;
            const int32_t tx_last  = (c->x1 - 1) / c->tile_w;
            const int32_t ty_first = band_y0 / c->tile_h;
            const int32_t ty_last  = (band_y1 - 1) / c->tile_h;

            alignas(16) uint8_t acc[0x180]{};
            bool acc_locked = false;
            int32_t astr = 0, rstr = 0;
            bool do_a = false, do_c = false;
            uint8_t clean_fl = 0;
            uint64_t local_nt = 0;
            uint64_t local_clean_skips = 0;

            for (int32_t ty = ty_first; ty <= ty_last; ++ty) {
                const int32_t ty0 = ty * c->tile_h;
                const int32_t iy0 = (ty0 > band_y0) ? ty0 : band_y0;
                const int32_t iy1 = (ty0 + c->tile_h < band_y1) ? (ty0 + c->tile_h) : band_y1;
                const int32_t rh  = iy1 - iy0;
                if (rh <= 0) continue;

                for (int32_t tx = tx_first; tx <= tx_last; ++tx) {
                    const int32_t tx0 = tx * c->tile_w;
                    const int32_t ix0 = (tx0 > c->x0) ? tx0 : c->x0;
                    const int32_t ix1 = (tx0 + c->tile_w < c->x1) ? (tx0 + c->tile_w) : c->x1;
                    const int32_t rw  = ix1 - ix0;
                    if (rw <= 0) continue;

                    uint8_t* te = get_tile_entry_inline(c->offscreen, ix0, iy0);
                    const uintptr_t tb_ptr = te ? *reinterpret_cast<const uintptr_t*>(te + 0x38) : 0u;
                    if (tb_ptr == 0u) {
                        if (c->skip_unalloc) continue;
                    } else if (c->can_track_clean) {
                        const uintptr_t tb_ctrl = *reinterpret_cast<const uintptr_t*>(te + 0x40);
                        if (g_tile_clean_table.is_clean(te, tb_ptr, tb_ctrl, c->fill_alpha, c->req_clean_fl)) {
                            ++local_clean_skips;
                            continue;
                        }
                    }

                    if (!acc_locked) {
                        s->fn_acc_ctor_(acc, c->offscreen);
                        if (s->fn_acc_lock_(acc, 1, lock_rc) == 0) {
                            s->fn_acc_dtor_(acc);
                            c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                            return;
                        }
                        astr = s->fn_acc_astr_(acc);
                        rstr = s->fn_acc_rstr_(acc);
                        const uint32_t fmt = static_cast<uint32_t>(s->fn_acc_fmt_(acc));
                        do_a = (fmt & 0x01u) != 0u;
                        do_c = (fmt & 0x70u) != 0u;
                        clean_fl = (do_a ? 1u : 0u) | (do_c ? 2u : 0u);
                        acc_locked = true;
                    }

                    const int32_t valid_w = std::min<int32_t>(c->tile_w, c->ow - tx0);
                    const int32_t valid_h = std::min<int32_t>(c->tile_h, c->oh - ty0);
                    const bool full_valid = (ix0 == tx0 && iy0 == ty0 && rw == valid_w && rh == valid_h);

                    {
                        ScopedSkipSlabZero skip_zero(327680u, full_valid && c->tile_w == 256 && c->tile_h == 256 && do_a && do_c);
                        s->fn_move_to_(acc, ix0, iy0);
                    }

                    if (do_a) {
                        uint8_t* ap = s->fn_acc_alpha_(acc);
                        const int32_t abpp = (rw == c->tile_w && rh == c->tile_h) ? 1 : s->fn_acc_abpp_(acc);
                        if (ap && abpp > 0 && astr > 0) {
                            const int32_t row_b = (rw == c->tile_w && rh == c->tile_h) ? astr : (rw * abpp);
                            fill_rect_rows_avx2(ap, astr, c->fill_alpha, row_b, rh);
                        }
                    }
                    if (do_c) {
                        uint8_t* rp = s->fn_acc_rgb_(acc);
                        const int32_t rbpp = (rw == c->tile_w && rh == c->tile_h) ? 4 : s->fn_acc_rbpp_(acc);
                        if (rp && rbpp > 0 && rstr > 0) {
                            const int32_t row_b = (rw == c->tile_w && rh == c->tile_h) ? rstr : (rw * rbpp);
                            fill_rect_rows_avx2(rp, rstr, 0xFFu, row_b, rh);
                        }
                    }

                    // Hand off to detour_tile_unlock_write(te) so this full-valid cleared tile is
                    // recorded clean WHILE still holding CSP's exclusive per-tile RW lock!
                    if (c->can_track_clean && full_valid && te && clean_fl != 0u) {
                        tl_clean_clear_te    = te;
                        tl_clean_clear_alpha = c->fill_alpha;
                        tl_clean_clear_flags = clean_fl;
                    } else {
                        tl_clean_clear_te = nullptr;
                    }
                    if (rw == c->tile_w && rh == c->tile_h) {
                        ++local_nt;
                    }
                }
            }

            if (acc_locked) {
                s->fn_acc_dtor_(acc);
            }
            tl_clean_clear_te = nullptr;
            if (local_nt > 0) {
                c->nt_tiles.fetch_add(local_nt, std::memory_order_relaxed);
            }
            if (local_clean_skips > 0) {
                c->clean_skips.fetch_add(local_clean_skips, std::memory_order_relaxed);
            }
        };

        bool did_mt = false;
        if (nb >= 2) {
            did_mt = pool.dispatch(nb, run_clear_band, &ctx, max_threads);
        } else {
            run_clear_band(&ctx, 0);
        }

        const uint64_t cs = ctx.clean_skips.load(std::memory_order_relaxed);
        if (cs > 0) {
            g_tile_clean_table.clear_skips.fetch_add(cs, std::memory_order_relaxed);
        }

        int32_t final_rc = 1;
        const uint32_t fails = ctx.fail_mask.load(std::memory_order_acquire);
        if (fails != 0) {
            for (int32_t i = 0; i < nb; ++i) {
                if (fails & (1u << static_cast<uint32_t>(i))) {
                    const int32_t br[4] = { x0, by0[i], x1, by1[i] };
                    if (orig(offscreen, br, use_default_alpha) == 0) final_rc = 0;
                }
            }
        }
        if (track && (did_mt || fails == 0)) {
            stats.clear_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
            stats.clear_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
            const uint64_t ntt = ctx.nt_tiles.load(std::memory_order_relaxed);
            if (ntt > 0) stats.clear_rect_nt_tiles.fetch_add(ntt, std::memory_order_relaxed);
        }
        return final_rc;
    }

    // ------------------------------------------------------------------------
    // ENGINE 41v3 (v3.7.43): Direct 7-Core Lock-Once Sparse-Alpha AVX2 PWOffscreen::CompositeRect
    // Fixed arg9=blend_mode, arg10=opacity ABI (verified @ 0x14345FAE0 -> 0x14348DAA0
    // where [rbp+0x3E0] -> br.blend_mode (+0x44) and [rbp+0x3E8] -> br.opacity (+0x48)!).
    // Scans src_alpha read-only in L3 with AVX2, skipping 100% of empty overlay tiles
    // without touching dst or src_rgb, lazily locking dst ONCE per non-empty band, and
    // blending only the tight non-zero row span [nz0..nz1].
    // ------------------------------------------------------------------------
    template <typename PoolT>
    int32_t composite_rect_mt(
        PWOffCompositeRectFn orig,
        void*                dst_off,
        int32_t              dst_x,
        int32_t              dst_y,
        int32_t              w,
        int32_t              h,
        void*                src_off,
        int32_t              src_x,
        int32_t              src_y,
        int32_t              blend_mode,
        int32_t              opacity,
        int32_t              flags,
        int32_t              use_color,
        const void*          color_ptr,
        int32_t              use_mask,
        const void*          mask_ptr,
        PoolT&               pool,
        uint32_t             max_threads,
        TurboStats&          stats,
        bool                 track,
        bool                 prefer_inline = false
    ) const noexcept {
        if (!dst_off || !src_off || dst_off == src_off ||
            !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ || !fn_get_fmt_ ||
            g_in_parallel_for || !offscreen_has_no_locks(dst_off)) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }

        // v3.8.6 FAST-BAIL: Avoid 8 indirect CSP helper calls on 70,707+ tiny or non-Normal
        // brush-dab calls that cannot use either direct_sparse_ok or MT!
        const int64_t raw_area = (w > 0 && h > 0) ? (static_cast<int64_t>(w) * static_cast<int64_t>(h)) : 0LL;
        if (raw_area <= 0LL) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }
        const int64_t fast_min_mt = prefer_inline ? 786432LL : 524288LL;
        const bool can_sparse = (blend_mode == 0 && use_color == 0 && use_mask == 0 && raw_area >= 4096LL);
        const bool can_mt     = (max_threads > 1 && w >= 256 && raw_area >= fast_min_mt);
        if (!can_sparse && !can_mt && !(blend_mode == 0 && opacity == 0 && use_mask == 0)) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }

        const int32_t dw = fn_get_w_(dst_off);
        const int32_t dh = fn_get_h_(dst_off);
        const int32_t sw = fn_get_w_(src_off);
        const int32_t sh = fn_get_h_(src_off);

        int32_t adj_dx = dst_x, adj_dy = dst_y;
        int32_t adj_sx = src_x, adj_sy = src_y;
        int32_t adj_w  = w,     adj_h  = h;

        if (adj_dx < 0) { adj_sx -= adj_dx; adj_w += adj_dx; adj_dx = 0; }
        if (adj_sx < 0) { adj_dx -= adj_sx; adj_w += adj_sx; adj_sx = 0; }
        if (adj_dy < 0) { adj_sy -= adj_dy; adj_h += adj_dy; adj_dy = 0; }
        if (adj_sy < 0) { adj_dy -= adj_sy; adj_h += adj_sy; adj_sy = 0; }

        if (adj_dx + adj_w > dw) adj_w = dw - adj_dx;
        if (adj_sx + adj_w > sw) adj_w = sw - adj_sx;
        if (adj_dy + adj_h > dh) adj_h = dh - adj_dy;
        if (adj_sy + adj_h > sh) adj_h = sh - adj_sy;

        if (adj_w <= 0 || adj_h <= 0) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }

        if (blend_mode == 0 && opacity == 0 && use_mask == 0) {
            return 1;
        }

        const int32_t tile_w = fn_get_tile_w_(dst_off);
        const int32_t tile_h = fn_get_tile_h_(dst_off);
        const int32_t src_tw = fn_get_tile_w_(src_off);
        const int32_t src_th = fn_get_tile_h_(src_off);
        const int64_t area   = static_cast<int64_t>(adj_w) * static_cast<int64_t>(adj_h);
        const auto* dst_b    = reinterpret_cast<const uint8_t*>(dst_off);
        const auto* src_b    = reinterpret_cast<const uint8_t*>(src_off);
        const int32_t dst_bpc = *reinterpret_cast<const int32_t*>(dst_b + 0x9C);
        const int32_t src_bpc = *reinterpret_cast<const int32_t*>(src_b + 0x9C);
        const int64_t min_area = prefer_inline ? 786432LL : 524288LL;
        const bool want_mt = (max_threads > 1 && adj_w >= 256 && adj_h > tile_h && area >= min_area);

        const bool direct_sparse_ok =
            (blend_mode == 0 && use_color == 0 && use_mask == 0 &&
             opacity > 0 && opacity <= 256 &&
             tile_w >= 64 && tile_h >= 64 && src_tw == tile_w && src_th == tile_h &&
             area >= 4096LL &&
             fn_get_fmt_(dst_off) == 0x21 && fn_get_fmt_(src_off) == 0x21 &&
             dst_bpc == 1 && src_bpc == 1 &&
             fn_get_def_alpha_ && fn_is_tile_alloc_ &&
             fn_acc_ctor_ && fn_acc_dtor_ && fn_acc_lock_ && fn_move_to_ &&
             fn_acc_alpha_ && fn_acc_rgb_ && fn_acc_astr_ && fn_acc_rstr_ &&
             fn_acc_abpp_ && fn_acc_rbpp_ &&
             offscreen_has_no_locks(src_off));

        if (direct_sparse_ok) {
            const int32_t src_def_alpha = fn_get_def_alpha_(src_off);
            {
                int32_t bx0[kMaxBands]{}, bx1[kMaxBands]{};
                int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
                int32_t nb = 1;
                const bool wide_strip_mt =
                    (max_threads > 1 && adj_h <= tile_h * 2 && adj_w >= tile_w * 2 &&
                     area >= (prefer_inline ? 524288LL : 262144LL));
                if (wide_strip_mt) {
                    const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                    nb = split_tile_aligned_bands(adj_dx, adj_dx + adj_w, tile_w, req_bands, bx0, bx1);
                    if (nb < 1) { bx0[0] = adj_dx; bx1[0] = adj_dx + adj_w; nb = 1; }
                    for (int32_t k = 0; k < nb; ++k) { by0[k] = adj_dy; by1[k] = adj_dy + adj_h; }
                } else if (want_mt) {
                    const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                    nb = split_tile_aligned_bands(adj_dy, adj_dy + adj_h, tile_h, req_bands, by0, by1);
                    if (nb < 1) { by0[0] = adj_dy; by1[0] = adj_dy + adj_h; nb = 1; }
                    for (int32_t k = 0; k < nb; ++k) { bx0[k] = adj_dx; bx1[k] = adj_dx + adj_w; }
                } else {
                    bx0[0] = adj_dx; bx1[0] = adj_dx + adj_w;
                    by0[0] = adj_dy; by1[0] = adj_dy + adj_h;
                }

                struct SparseCompCtx {
                    const CanvasMtTurboEngine* self;
                    void*                      dst_off;
                    void*                      src_off;
                    int32_t                    adj_dx, adj_dy, adj_w;
                    int32_t                    adj_sx, adj_sy;
                    int32_t                    tile_w, tile_h;
                    int32_t                    opacity, comp_alpha, src_def_alpha;
                    const int32_t*             bx0;
                    const int32_t*             bx1;
                    const int32_t*             by0;
                    const int32_t*             by1;
                    std::atomic<uint32_t>      fail_mask{0};
                    std::atomic<uint64_t>      tiles_skipped{0};
                    std::atomic<uint64_t>      tiles_blended{0};
                } sctx{
                    this, dst_off, src_off, adj_dx, adj_dy, adj_w, adj_sx, adj_sy,
                    tile_w, tile_h, opacity, (flags == 0) ? 1 : 0, src_def_alpha, bx0, bx1, by0, by1
                };

                auto run_sparse_band = [](void* p, int32_t idx) {
                    auto* c = reinterpret_cast<SparseCompCtx*>(p);
                    const auto* s = c->self;
                    const int32_t d_x0 = c->bx0[idx];
                    const int32_t d_x1 = c->bx1[idx];
                    const int32_t d_y0 = c->by0[idx];
                    const int32_t d_y1 = c->by1[idx];
                    const int32_t off_x = c->adj_sx - c->adj_dx;
                    const int32_t off_y = c->adj_sy - c->adj_dy;
                    const int32_t dst_rc[4] = { d_x0, d_y0, d_x1, d_y1 };
                    const int32_t src_rc[4] = { d_x0 + off_x, d_y0 + off_y, d_x1 + off_x, d_y1 + off_y };

                    alignas(16) uint8_t sacc[0x180]{};
                    alignas(16) uint8_t dacc[0x180]{};
                    s->fn_acc_ctor_(sacc, c->src_off);
                    if (s->fn_acc_lock_(sacc, 0, src_rc) == 0) {
                        s->fn_acc_dtor_(sacc);
                        c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                        return;
                    }
                    const int32_t s_abpp = s->fn_acc_abpp_(sacc);
                    const int32_t s_rbpp = s->fn_acc_rbpp_(sacc);
                    const int32_t s_astr = s->fn_acc_astr_(sacc);
                    const int32_t s_rstr = s->fn_acc_rstr_(sacc);
                    if (s_abpp != 1 || s_rbpp != 4 || s_astr <= 0 || s_rstr <= 0) {
                        s->fn_acc_dtor_(sacc);
                        c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                        return;
                    }

                    bool dacc_locked = false;
                    int32_t d_astr = 0, d_rstr = 0;
                    uint64_t local_skip = 0, local_blend = 0;

                    const int32_t tw = c->tile_w;
                    const int32_t th = c->tile_h;
                    const int32_t dty_first = d_y0 / th;
                    const int32_t dty_last  = (d_y1 - 1) / th;
                    const int32_t dtx_first = d_x0 / tw;
                    const int32_t dtx_last  = (d_x1 - 1) / tw;

                    for (int32_t dty = dty_first; dty <= dty_last; ++dty) {
                        const int32_t iy0 = std::max<int32_t>(d_y0, dty * th);
                        const int32_t iy1 = std::min<int32_t>(d_y1, (dty + 1) * th);
                        if (iy1 <= iy0) continue;

                        const int32_t sy_lo = iy0 + off_y;
                        const int32_t sy_hi = iy1 + off_y;
                        const int32_t sty_first = sy_lo / th;
                        const int32_t sty_last  = (sy_hi - 1) / th;

                        for (int32_t dtx = dtx_first; dtx <= dtx_last; ++dtx) {
                            const int32_t ix0 = std::max<int32_t>(d_x0, dtx * tw);
                            const int32_t ix1 = std::min<int32_t>(d_x1, (dtx + 1) * tw);
                            if (ix1 <= ix0) continue;

                            const int32_t sx_lo = ix0 + off_x;
                            const int32_t sx_hi = ix1 + off_x;
                            const int32_t stx_first = sx_lo / tw;
                            const int32_t stx_last  = (sx_hi - 1) / tw;

                            for (int32_t sty = sty_first; sty <= sty_last; ++sty) {
                                const int32_t rsy0 = std::max<int32_t>(sy_lo, sty * th);
                                const int32_t rsy1 = std::min<int32_t>(sy_hi, (sty + 1) * th);
                                const int32_t rh   = rsy1 - rsy0;
                                if (rh <= 0) continue;
                                const int32_t rdy0 = rsy0 - off_y;

                                for (int32_t stx = stx_first; stx <= stx_last; ++stx) {
                                    const int32_t rsx0 = std::max<int32_t>(sx_lo, stx * tw);
                                    const int32_t rsx1 = std::min<int32_t>(sx_hi, (stx + 1) * tw);
                                    const int32_t rw   = rsx1 - rsx0;
                                    if (rw <= 0) continue;
                                    const int32_t rdx0 = rsx0 - off_x;

                                    uint8_t* src_te = get_tile_entry_inline(c->src_off, rsx0, rsy0);
                                    const uintptr_t src_tb = src_te ? *reinterpret_cast<const uintptr_t*>(src_te + 0x38) : 0u;
                                    if (src_tb == 0u) {
                                        if (c->src_def_alpha == 0) {
                                            ++local_skip;
                                            continue;
                                        }
                                        // Non-zero default alpha on unallocated tile -> fall back band to stock
                                        if (dacc_locked) s->fn_acc_dtor_(dacc);
                                        s->fn_acc_dtor_(sacc);
                                        c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                                        return;
                                    }
                                    if (c->src_def_alpha == 0) {
                                        const uintptr_t src_ctrl = *reinterpret_cast<const uintptr_t*>(src_te + 0x40);
                                        if (g_tile_clean_table.is_clean(src_te, src_tb, src_ctrl, 0u, 1u)) {
                                            ++local_skip;
                                            g_tile_clean_table.comp_skips.fetch_add(1, std::memory_order_relaxed);
                                            continue; // O(1) 5ns skip — tile known 100% alpha=0 from ClearRect!
                                        }
                                    }
                                    if (s->fn_move_to_(sacc, rsx0, rsy0) == 0) continue;
                                    const uint8_t* sa = s->fn_acc_alpha_(sacc);
                                    if (!sa) { ++local_skip; continue; }

                                    int32_t nz0 = 0, nz1 = 0;
                                    if (!find_nonzero_alpha_row_span_avx2(sa, s_astr, rw, rh, nz0, nz1)) {
                                        ++local_skip;
                                        continue; // 100% blank tile -> zero dst lock, zero RGB reads/writes!
                                    }
                                    const uint8_t* sr = s->fn_acc_rgb_(sacc);
                                    if (!sr) continue;

                                    if (!dacc_locked) {
                                        s->fn_acc_ctor_(dacc, c->dst_off);
                                        if (s->fn_acc_lock_(dacc, 1, dst_rc) == 0) {
                                            s->fn_acc_dtor_(dacc);
                                            s->fn_acc_dtor_(sacc);
                                            c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                                            return;
                                        }
                                        const int32_t d_abpp = s->fn_acc_abpp_(dacc);
                                        const int32_t d_rbpp = s->fn_acc_rbpp_(dacc);
                                        d_astr = s->fn_acc_astr_(dacc);
                                        d_rstr = s->fn_acc_rstr_(dacc);
                                        if (d_abpp != 1 || d_rbpp != 4 || d_astr <= 0 || d_rstr <= 0) {
                                            s->fn_acc_dtor_(dacc);
                                            s->fn_acc_dtor_(sacc);
                                            c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                                            return;
                                        }
                                        dacc_locked = true;
                                    }

                                    if (s->fn_move_to_(dacc, rdx0, rdy0 + nz0) == 0) {
                                        s->fn_acc_dtor_(dacc);
                                        s->fn_acc_dtor_(sacc);
                                        c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                                        return;
                                    }
                                    uint8_t* da = s->fn_acc_alpha_(dacc);
                                    uint8_t* dr = s->fn_acc_rgb_(dacc);
                                    if (!da || !dr) continue;

                                    PWBlockRender br{};
                                    br.src_rgb          = const_cast<uint8_t*>(sr + static_cast<ptrdiff_t>(nz0) * s_rstr);
                                    br.src_alpha        = const_cast<uint8_t*>(sa + static_cast<ptrdiff_t>(nz0) * s_astr);
                                    br.dst_rgb          = dr;
                                    br.dst_alpha        = da;
                                    br.mask             = nullptr;
                                    br.width            = rw;
                                    br.height           = (nz1 - nz0 + 1);
                                    br.aligned8         = ((rw & 7) == 0) ? 1 : 0;
                                    br.dst_mode         = 1;
                                    br.blend_mode       = 0;
                                    br.opacity          = c->opacity;
                                    br.composite_alpha  = c->comp_alpha;
                                    br.src_format_flags = 0x21u;
                                    br.dst_format_flags = 0x21u;
                                    br.src_rgb_stride   = s_rstr;
                                    br.src_alpha_stride = s_astr;
                                    br.dst_rgb_stride   = d_rstr;
                                    br.dst_alpha_stride = d_astr;
                                    br.src_bpp          = 4;
                                    br.dst_bpp          = 4;

                                    if (c->opacity >= 256) {
                                        if (c->comp_alpha != 0) avx2_normal_rgb_100_alpha1(&br);
                                        else                    avx2_normal_rgb_100_alpha0(&br);
                                    } else {
                                        avx2_normal_rgb_opacity(&br);
                                    }
                                    ++local_blend;
                                }
                            }
                        }
                    }

                    if (dacc_locked) s->fn_acc_dtor_(dacc);
                    s->fn_acc_dtor_(sacc);
                    if (local_skip)  c->tiles_skipped.fetch_add(local_skip, std::memory_order_relaxed);
                    if (local_blend) c->tiles_blended.fetch_add(local_blend, std::memory_order_relaxed);
                };

                bool did_mt = false;
                if (nb >= 2) {
                    did_mt = pool.dispatch(nb, run_sparse_band, &sctx, max_threads);
                } else {
                    run_sparse_band(&sctx, 0);
                }
                int32_t final_rc = 1;
                const uint32_t fails = sctx.fail_mask.load(std::memory_order_acquire);
                if (fails != 0) {
                    e41v2_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                    for (int32_t i = 0; i < nb; ++i) {
                        if (fails & (1u << static_cast<uint32_t>(i))) {
                            const int32_t dx = bx0[i] - adj_dx;
                            const int32_t bw = bx1[i] - bx0[i];
                            const int32_t dy = by0[i] - adj_dy;
                            const int32_t bh = by1[i] - by0[i];
                            if (orig(dst_off, bx0[i], by0[i], bw, bh,
                                     src_off, adj_sx + dx, adj_sy + dy,
                                     blend_mode, opacity, flags,
                                     use_color, color_ptr, use_mask, mask_ptr) == 0) {
                                final_rc = 0;
                            }
                        }
                    }
                } else {
                    e41v2_sparse_hits_.fetch_add(1, std::memory_order_relaxed);
                    e41v2_tiles_skipped_.fetch_add(sctx.tiles_skipped.load(std::memory_order_relaxed), std::memory_order_relaxed);
                    e41v2_tiles_blended_.fetch_add(sctx.tiles_blended.load(std::memory_order_relaxed), std::memory_order_relaxed);
                }
                if (track && (did_mt || fails == 0)) {
                    stats.composite_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
                    stats.composite_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
                }
                return final_rc;
            }
        }

        e41v2_fallbacks_.fetch_add(1, std::memory_order_relaxed);
        if (!want_mt || tile_h < 64 || fn_get_fmt_(dst_off) != 0x21) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
        const int32_t nb = split_tile_aligned_bands(adj_dy, adj_dy + adj_h, tile_h, req_bands, by0, by1);
        if (nb < 2) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                        blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
        }

        struct CompCtx {
            PWOffCompositeRectFn orig;
            void*                dst_off;
            int32_t              adj_dx, adj_dy, adj_w;
            void*                src_off;
            int32_t              adj_sx, adj_sy;
            int32_t              blend_mode, opacity, flags, use_color;
            const void*          color_ptr;
            int32_t              use_mask;
            const void*          mask_ptr;
            const int32_t*       by0;
            const int32_t*       by1;
            std::atomic<uint32_t> fail_mask{0};
        } ctx{
            orig, dst_off, adj_dx, adj_dy, adj_w, src_off, adj_sx, adj_sy,
            blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr, by0, by1
        };

        const bool did_mt = pool.dispatch(
            nb,
            [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<CompCtx*>(p);
                const int32_t dy = c->by0[idx] - c->adj_dy;
                const int32_t bh = c->by1[idx] - c->by0[idx];
                const int32_t rc = c->orig(
                    c->dst_off, c->adj_dx, c->by0[idx], c->adj_w, bh,
                    c->src_off, c->adj_sx, c->adj_sy + dy,
                    c->blend_mode, c->opacity, c->flags,
                    c->use_color, c->color_ptr, c->use_mask, c->mask_ptr
                );
                if (rc == 0) {
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                }
            },
            &ctx,
            max_threads
        );

        int32_t final_rc = 1;
        const uint32_t fails = ctx.fail_mask.load(std::memory_order_acquire);
        if (fails != 0) {
            for (int32_t i = 0; i < nb; ++i) {
                if (fails & (1u << static_cast<uint32_t>(i))) {
                    const int32_t dy = by0[i] - adj_dy;
                    const int32_t bh = by1[i] - by0[i];
                    if (orig(dst_off, adj_dx, by0[i], adj_w, bh,
                             src_off, adj_sx, adj_sy + dy,
                             blend_mode, opacity, flags,
                             use_color, color_ptr, use_mask, mask_ptr) == 0) {
                        final_rc = 0;
                    }
                }
            }
        }
        if (track && did_mt) {
            stats.composite_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
            stats.composite_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
        }
        return final_rc;
    }

    uint64_t e41v2_sparse_hits()   const noexcept { return e41v2_sparse_hits_.load(std::memory_order_relaxed); }
    uint64_t e41v2_fallbacks()     const noexcept { return e41v2_fallbacks_.load(std::memory_order_relaxed); }
    uint64_t e41v2_tiles_skipped() const noexcept { return e41v2_tiles_skipped_.load(std::memory_order_relaxed); }
    uint64_t e41v2_tiles_blended() const noexcept { return e41v2_tiles_blended_.load(std::memory_order_relaxed); }

    // ------------------------------------------------------------------------
    // ENGINE 42v2 (v3.7.41): Direct 7-Core Lock-Once Skip-Clean AVX2 PWOffscreen::FillRect
    // Eliminates TileIter + per-tile lock overhead AND skips already-matching tiles
    // read-only in L3 (zero DDR5 writebacks on gray canvas pasteboard fills during panning!).
    // ------------------------------------------------------------------------
    template <typename PoolT>
    int32_t fill_rect_mt(
        PWOffFillRectFn  orig,
        void*            offscreen,
        const int32_t*   rect,
        const void*      rgb_color,
        const void*      alpha_color,
        PoolT&           pool,
        uint32_t         max_threads,
        TurboStats&      stats,
        bool             track,
        bool             prefer_inline = false
    ) const noexcept {
        if (!offscreen || !rect || !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ ||
            g_in_parallel_for || !offscreen_has_no_locks(offscreen)) {
            return orig(offscreen, rect, rgb_color, alpha_color);
        }

        const int32_t ow = fn_get_w_(offscreen);
        const int32_t oh = fn_get_h_(offscreen);
        const int32_t x0 = std::max<int32_t>(0, rect[0]);
        const int32_t y0 = std::max<int32_t>(0, rect[1]);
        const int32_t x1 = std::min<int32_t>(ow, rect[2]);
        const int32_t y1 = std::min<int32_t>(oh, rect[3]);
        const int32_t cw = x1 - x0;
        const int32_t ch = y1 - y0;
        if (cw <= 0 || ch <= 0) return orig(offscreen, rect, rgb_color, alpha_color);

        const int32_t tile_w = fn_get_tile_w_(offscreen);
        const int32_t tile_h = fn_get_tile_h_(offscreen);
        const int64_t area   = static_cast<int64_t>(cw) * static_cast<int64_t>(ch);
        const int64_t min_area = prefer_inline ? 786432LL : 524288LL;
        const bool want_mt = (max_threads > 1 && tile_h >= 64 && ch > tile_h && area >= min_area);

        const auto* off_b = reinterpret_cast<const uint8_t*>(offscreen);
        const int32_t off_bpc = *reinterpret_cast<const int32_t*>(off_b + 0x9C);
        const bool has_alpha = (alpha_color != nullptr);
        const uint8_t a_val = has_alpha
            ? static_cast<uint8_t>((*reinterpret_cast<const uint32_t*>(alpha_color)) >> 24)
            : 0xFFu;
        if (has_alpha && a_val == 0u && fn_get_fmt_ && fn_get_fmt_(offscreen) == 0x21 && off_bpc == 1) {
            return 1; // Exact match to 0x14341AC20 / blend_solid_rgbx_rect_avx2(a==0): pure no-op!
        }
        const bool direct_fill_ok =
            (rgb_color != nullptr &&
             a_val > 0u &&
             tile_w >= 64 && tile_h >= 64 &&
             area >= 4096LL &&
             fn_get_fmt_ && fn_get_fmt_(offscreen) == 0x21 &&
             off_bpc == 1 &&
             fn_acc_ctor_ && fn_acc_dtor_ && fn_acc_lock_ && fn_move_to_ &&
             fn_acc_alpha_ && fn_acc_rgb_ && fn_acc_astr_ && fn_acc_rstr_ &&
             fn_acc_abpp_ && fn_acc_rbpp_);

        if (direct_fill_ok) {
            const auto* c32 = reinterpret_cast<const uint32_t*>(rgb_color);
            const uint8_t r = static_cast<uint8_t>(c32[0] >> 24);
            const uint8_t g = static_cast<uint8_t>(c32[1] >> 24);
            const uint8_t b = static_cast<uint8_t>(c32[2] >> 24);
            const uint32_t px32 = 0xFF000000u
                                | (static_cast<uint32_t>(r) << 16)
                                | (static_cast<uint32_t>(g) << 8)
                                | static_cast<uint32_t>(b);
            const uint32_t premul_zero_bgr =
                (a_val == 255u)
                    ? (px32 & 0x00FFFFFFu)
                    : ((static_cast<uint32_t>((static_cast<uint32_t>(r) * a_val) / 255u) << 16) |
                       (static_cast<uint32_t>((static_cast<uint32_t>(g) * a_val) / 255u) << 8)  |
                        static_cast<uint32_t>((static_cast<uint32_t>(b) * a_val) / 255u));

            int32_t bx0[kMaxBands]{}, bx1[kMaxBands]{};
            int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
            int32_t nb = 1;
            const bool wide_strip_mt =
                (max_threads > 1 && ch <= tile_h * 2 && cw >= tile_w * 2 &&
                 area >= (prefer_inline ? 524288LL : 262144LL));
            if (wide_strip_mt) {
                const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                nb = split_tile_aligned_bands(x0, x1, tile_w, req_bands, bx0, bx1);
                if (nb < 1) { bx0[0] = x0; bx1[0] = x1; nb = 1; }
                for (int32_t i = 0; i < nb; ++i) { by0[i] = y0; by1[i] = y1; }
            } else if (want_mt) {
                const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                nb = split_tile_aligned_bands(y0, y1, tile_h, req_bands, by0, by1);
                if (nb < 1) { by0[0] = y0; by1[0] = y1; nb = 1; }
                for (int32_t i = 0; i < nb; ++i) { bx0[i] = x0; bx1[i] = x1; }
            } else {
                bx0[0] = x0; bx1[0] = x1;
                by0[0] = y0; by1[0] = y1;
            }

            struct DirectFillCtx {
                const CanvasMtTurboEngine* self;
                void*                      offscreen;
                int32_t                    ow, oh;
                int32_t                    tile_w, tile_h;
                uint32_t                   px32;
                uint32_t                   premul_zero_bgr;
                uint8_t                    r, g, b, a_val;
                bool                       preserve_x;
                const int32_t*             bx0;
                const int32_t*             bx1;
                const int32_t*             by0;
                const int32_t*             by1;
                std::atomic<uint32_t>      fail_mask{0};
            } fctx{ this, offscreen, ow, oh, tile_w, tile_h, px32, premul_zero_bgr, r, g, b, a_val, has_alpha, bx0, bx1, by0, by1 };

            auto run_fill_band = [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<DirectFillCtx*>(p);
                const auto* s = c->self;
                const int32_t band_x0 = c->bx0[idx];
                const int32_t band_x1 = c->bx1[idx];
                const int32_t band_y0 = c->by0[idx];
                const int32_t band_y1 = c->by1[idx];
                const int32_t lock_rc[4] = { band_x0, band_y0, band_x1, band_y1 };

                alignas(16) uint8_t acc[0x180]{};
                s->fn_acc_ctor_(acc, c->offscreen);
                if (s->fn_acc_lock_(acc, 1, lock_rc) == 0) {
                    s->fn_acc_dtor_(acc);
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                    return;
                }
                const int32_t abpp = s->fn_acc_abpp_(acc);
                const int32_t rbpp = s->fn_acc_rbpp_(acc);
                const int32_t astr = s->fn_acc_astr_(acc);
                const int32_t rstr = s->fn_acc_rstr_(acc);
                if (abpp != 1 || rbpp != 4 || astr <= 0 || rstr <= 0) {
                    s->fn_acc_dtor_(acc);
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                    return;
                }

                const int32_t tx_first = band_x0 / c->tile_w;
                const int32_t tx_last  = (band_x1 - 1) / c->tile_w;
                const int32_t ty_first = band_y0 / c->tile_h;
                const int32_t ty_last  = (band_y1 - 1) / c->tile_h;

                for (int32_t ty = ty_first; ty <= ty_last; ++ty) {
                    const int32_t ty0 = ty * c->tile_h;
                    const int32_t iy0 = std::max<int32_t>(band_y0, ty0);
                    const int32_t iy1 = std::min<int32_t>(band_y1, ty0 + c->tile_h);
                    const int32_t rh  = iy1 - iy0;
                    if (rh <= 0) continue;
                    const int32_t valid_h = std::min<int32_t>(c->tile_h, c->oh - ty0);

                    for (int32_t tx = tx_first; tx <= tx_last; ++tx) {
                        const int32_t tx0 = tx * c->tile_w;
                        const int32_t ix0 = std::max<int32_t>(band_x0, tx0);
                        const int32_t ix1 = std::min<int32_t>(band_x1, tx0 + c->tile_w);
                        const int32_t rw  = ix1 - ix0;
                        if (rw <= 0) continue;
                        const int32_t valid_w = std::min<int32_t>(c->tile_w, c->ow - tx0);
                        const bool full_valid = (c->tile_w == 256 && c->tile_h == 256 &&
                                                 ix0 == tx0 && iy0 == ty0 && rw == valid_w && rh == valid_h);

                        bool zero_skipped = false;
                        int32_t mv_ok = 0;
                        if (full_valid) {
                            ScopedSkipSlabZero skip_zero(327680u, true);
                            mv_ok = s->fn_move_to_(acc, ix0, iy0);
                            zero_skipped = tl_slab_zero_was_skipped;
                            if (mv_ok == 0) ScopedSkipSlabZero::restore_zero_if_skipped();
                        } else if (c->tile_w == 256 && c->tile_h == 256 && valid_h > 0 && valid_h < 256) {
                            ScopedPartialRowSlabZero part_zero(327680u, static_cast<uint32_t>(valid_h), true);
                            mv_ok = s->fn_move_to_(acc, ix0, iy0);
                        } else {
                            mv_ok = s->fn_move_to_(acc, ix0, iy0);
                        }
                        if (mv_ok == 0) {
                            s->fn_acc_dtor_(acc);
                            c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                            return;
                        }
                        uint8_t* ap = s->fn_acc_alpha_(acc);
                        uint8_t* rp = s->fn_acc_rgb_(acc);
                        if (c->a_val == 255u) {
                            if (ap) fill_rect_rows_avx2(ap, astr, 0xFFu, rw, rh);
                            if (rp) {
                                if (zero_skipped && c->preserve_x) {
                                    // Uninitialized tile would have been 0x00 -> (0 & 0xFF000000) | bgr == bgr (no RMW!)
                                    fill_u32_rows_avx2(rp, rstr, c->premul_zero_bgr, false, rw, rh);
                                } else {
                                    fill_u32_rows_avx2(rp, rstr, c->px32, c->preserve_x, rw, rh);
                                }
                            }
                        } else {
                            // Semi-transparent solid fill (1..254): bit-exact to blend_solid_rgbx_rect_avx2!
                            if (zero_skipped) {
                                // Fresh unallocated tile had dst_rgb=0 -> (0*(255-a) + src*a)/255, X=0, dst_a=0xFF!
                                if (ap) fill_rect_rows_avx2(ap, astr, 0xFFu, rw, rh);
                                if (rp) fill_u32_rows_avx2(rp, rstr, c->premul_zero_bgr, false, rw, rh);
                            } else if (rp && ap) {
                                tile_fill_avx2::blend_solid_rgbx_rect_avx2(
                                    rp, rstr, ap, astr, rw, rh, c->r, c->g, c->b, c->a_val);
                            }
                        }
                    }
                }
                s->fn_acc_dtor_(acc);
            };

            bool did_mt = false;
            if (nb >= 2) {
                did_mt = pool.dispatch(nb, run_fill_band, &fctx, max_threads);
            } else {
                run_fill_band(&fctx, 0);
            }
            int32_t final_rc = 1;
            const uint32_t fails = fctx.fail_mask.load(std::memory_order_acquire);
            if (fails != 0) {
                for (int32_t i = 0; i < nb; ++i) {
                    if (fails & (1u << static_cast<uint32_t>(i))) {
                        const int32_t br[4] = { bx0[i], by0[i], bx1[i], by1[i] };
                        if (orig(offscreen, br, rgb_color, alpha_color) == 0) final_rc = 0;
                    }
                }
            }
            if (track && (did_mt || fails == 0)) {
                stats.fill_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
                stats.fill_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
            }
            return final_rc;
        }

        if (!want_mt) {
            return orig(offscreen, rect, rgb_color, alpha_color);
        }

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
        const int32_t nb = split_tile_aligned_bands(y0, y1, tile_h, req_bands, by0, by1);
        if (nb < 2) {
            return orig(offscreen, rect, rgb_color, alpha_color);
        }

        struct FillCtx {
            PWOffFillRectFn orig;
            void*           offscreen;
            int32_t         x0, x1;
            const void*     rgb_color;
            const void*     alpha_color;
            const int32_t*  by0;
            const int32_t*  by1;
            std::atomic<uint32_t> fail_mask{0};
        } ctx{ orig, offscreen, x0, x1, rgb_color, alpha_color, by0, by1 };

        const bool did_mt = pool.dispatch(
            nb,
            [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<FillCtx*>(p);
                const int32_t br[4] = { c->x0, c->by0[idx], c->x1, c->by1[idx] };
                if (c->orig(c->offscreen, br, c->rgb_color, c->alpha_color) == 0) {
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                }
            },
            &ctx,
            max_threads
        );

        int32_t final_rc = 1;
        const uint32_t fails = ctx.fail_mask.load(std::memory_order_acquire);
        if (fails != 0) {
            for (int32_t i = 0; i < nb; ++i) {
                if (fails & (1u << static_cast<uint32_t>(i))) {
                    const int32_t br[4] = { x0, by0[i], x1, by1[i] };
                    if (orig(offscreen, br, rgb_color, alpha_color) == 0) final_rc = 0;
                }
            }
        }
        if (track && did_mt) {
            stats.fill_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
            stats.fill_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
        }
        return final_rc;
    }

    // ------------------------------------------------------------------------
    // ENGINE 44v2 (v3.7.40): Direct 7-Core Lock-Once AVX2 PWOffscreen::CopyRectSimple (0x1434614C0)
    // Eliminates stock 0x143468C70's per-row stride getter calls (300k/frame during unaligned pan!),
    // CRT memcpy call overhead, TileIter allocations, and boost::function setup while staying
    // 100% bit-exact to 0x143468C70 (verified: FmtEq @ 0x1434678F0 compares [off+0x98..+0xD4),
    // unalloc src skips unalloc dst else fills dst alpha=src_def_alpha, dst rgb=0xFF).
    // ------------------------------------------------------------------------
    template <typename PoolT>
    int32_t copy_rect_simple_mt(
        PWOffCopyRectSimpleFn orig,
        void*                 dst_off,
        int32_t               dst_x,
        int32_t               dst_y,
        int32_t               w,
        int32_t               h,
        void*                 src_off,
        int32_t               src_x,
        int32_t               src_y,
        uint32_t              copy_flags,
        PoolT&                pool,
        uint32_t              max_threads,
        TurboStats&           stats,
        bool                  track,
        bool                  prefer_inline = false
    ) const noexcept {
        if (!dst_off || !src_off || dst_off == src_off ||
            !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ || !fn_get_fmt_ ||
            g_in_parallel_for || !offscreen_has_no_locks(dst_off)) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y, copy_flags);
        }

        const int32_t dw = fn_get_w_(dst_off);
        const int32_t dh = fn_get_h_(dst_off);
        const int32_t sw = fn_get_w_(src_off);
        const int32_t sh = fn_get_h_(src_off);

        int32_t adj_dx = dst_x, adj_dy = dst_y;
        int32_t adj_sx = src_x, adj_sy = src_y;
        int32_t adj_w  = w,     adj_h  = h;

        if (adj_dx < 0) { adj_sx -= adj_dx; adj_w += adj_dx; adj_dx = 0; }
        if (adj_sx < 0) { adj_dx -= adj_sx; adj_w += adj_sx; adj_sx = 0; }
        if (adj_dy < 0) { adj_sy -= adj_dy; adj_h += adj_dy; adj_dy = 0; }
        if (adj_sy < 0) { adj_dy -= adj_sy; adj_h += adj_sy; adj_sy = 0; }

        if (adj_dx + adj_w > dw) adj_w = dw - adj_dx;
        if (adj_sx + adj_w > sw) adj_w = sw - adj_sx;
        if (adj_dy + adj_h > dh) adj_h = dh - adj_dy;
        if (adj_sy + adj_h > sh) adj_h = sh - adj_sy;

        if (adj_w <= 0 || adj_h <= 0) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y, copy_flags);
        }

        const int32_t tile_w = fn_get_tile_w_(dst_off);
        const int32_t tile_h = fn_get_tile_h_(dst_off);
        const int64_t area   = static_cast<int64_t>(adj_w) * static_cast<int64_t>(adj_h);
        const auto* dst_b    = reinterpret_cast<const uint8_t*>(dst_off);
        const auto* src_b    = reinterpret_cast<const uint8_t*>(src_off);
        const int32_t dst_bpc = *reinterpret_cast<const int32_t*>(dst_b + 0x9C);
        const bool direct_avx2_ok =
            (tile_w >= 64 && tile_h >= 64 &&
             area >= 4096LL &&
             fn_get_fmt_(dst_off) == 0x21 &&
             dst_bpc == 1 &&
             std::memcmp(dst_b + 0x98, src_b + 0x98, 0x3C) == 0 &&
             fn_get_def_alpha_ && fn_is_tile_alloc_ &&
             fn_acc_ctor_ && fn_acc_dtor_ && fn_acc_lock_ && fn_move_to_ &&
             fn_acc_alpha_ && fn_acc_rgb_ && fn_acc_astr_ && fn_acc_rstr_ &&
             fn_acc_abpp_ && fn_acc_rbpp_ &&
             offscreen_has_no_locks(src_off));

        const int64_t min_mt_area = prefer_inline ? 786432LL : 524288LL;
        const bool want_mt = (max_threads > 1 && adj_w >= 256 && adj_h > tile_h && area >= min_mt_area);

        if (direct_avx2_ok) {
            int32_t bx0[kMaxBands]{}, bx1[kMaxBands]{};
            int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
            int32_t nb = 1;
            const bool wide_strip_mt =
                (max_threads > 1 && adj_h <= tile_h * 2 && adj_w >= tile_w * 2 &&
                 area >= (prefer_inline ? 524288LL : 262144LL));
            if (wide_strip_mt) {
                const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                nb = split_tile_aligned_bands(adj_dx, adj_dx + adj_w, tile_w, req_bands, bx0, bx1);
                if (nb < 1) { bx0[0] = adj_dx; bx1[0] = adj_dx + adj_w; nb = 1; }
                for (int32_t k = 0; k < nb; ++k) { by0[k] = adj_dy; by1[k] = adj_dy + adj_h; }
            } else if (want_mt) {
                const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
                nb = split_tile_aligned_bands(adj_dy, adj_dy + adj_h, tile_h, req_bands, by0, by1);
                if (nb < 1) { by0[0] = adj_dy; by1[0] = adj_dy + adj_h; nb = 1; }
                for (int32_t k = 0; k < nb; ++k) { bx0[k] = adj_dx; bx1[k] = adj_dx + adj_w; }
            } else {
                bx0[0] = adj_dx; bx1[0] = adj_dx + adj_w;
                by0[0] = adj_dy; by1[0] = adj_dy + adj_h;
            }
            const uint8_t src_def_alpha = static_cast<uint8_t>(fn_get_def_alpha_(src_off) & 0xFF);
            struct DirectCopyCtx {
                const CanvasMtTurboEngine* self;
                void*                      dst_off;
                void*                      src_off;
                int32_t                    adj_dx, adj_dy, adj_w;
                int32_t                    adj_sx, adj_sy;
                int32_t                    tile_w, tile_h;
                uint8_t                    src_def_alpha;
                const int32_t*             bx0;
                const int32_t*             bx1;
                const int32_t*             by0;
                const int32_t*             by1;
                std::atomic<uint32_t>      fail_mask{0};
            } dctx{
                this, dst_off, src_off, adj_dx, adj_dy, adj_w, adj_sx, adj_sy,
                tile_w, tile_h, src_def_alpha, bx0, bx1, by0, by1
            };

            auto run_direct_band = [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<DirectCopyCtx*>(p);
                const auto* s = c->self;
                const int32_t d_x0 = c->bx0[idx];
                const int32_t d_x1 = c->bx1[idx];
                const int32_t d_y0 = c->by0[idx];
                const int32_t d_y1 = c->by1[idx];
                const int32_t off_x = c->adj_sx - c->adj_dx;
                const int32_t off_y = c->adj_sy - c->adj_dy;
                const int32_t dst_rc[4] = { d_x0, d_y0, d_x1, d_y1 };
                const int32_t src_rc[4] = { d_x0 + off_x, d_y0 + off_y, d_x1 + off_x, d_y1 + off_y };

                alignas(16) uint8_t dacc[0x180]{};
                alignas(16) uint8_t sacc[0x180]{};
                s->fn_acc_ctor_(dacc, c->dst_off);
                s->fn_acc_ctor_(sacc, c->src_off);
                if (s->fn_acc_lock_(dacc, 1, dst_rc) == 0) {
                    s->fn_acc_dtor_(sacc);
                    s->fn_acc_dtor_(dacc);
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                    return;
                }
                if (s->fn_acc_lock_(sacc, 0, src_rc) == 0) {
                    s->fn_acc_dtor_(sacc);
                    s->fn_acc_dtor_(dacc);
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                    return;
                }

                const int32_t d_abpp = s->fn_acc_abpp_(dacc);
                const int32_t d_rbpp = s->fn_acc_rbpp_(dacc);
                const int32_t s_abpp = s->fn_acc_abpp_(sacc);
                const int32_t s_rbpp = s->fn_acc_rbpp_(sacc);
                const int32_t d_astr = s->fn_acc_astr_(dacc);
                const int32_t d_rstr = s->fn_acc_rstr_(dacc);
                const int32_t s_astr = s->fn_acc_astr_(sacc);
                const int32_t s_rstr = s->fn_acc_rstr_(sacc);
                if (d_abpp != 1 || s_abpp != 1 || d_rbpp != 4 || s_rbpp != 4 ||
                    d_astr <= 0 || s_astr <= 0 || d_rstr <= 0 || s_rstr <= 0) {
                    s->fn_acc_dtor_(sacc);
                    s->fn_acc_dtor_(dacc);
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                    return;
                }

                const int32_t tw = c->tile_w;
                const int32_t th = c->tile_h;
                const int32_t d_ow = s->fn_get_w_(c->dst_off);
                const int32_t d_oh = s->fn_get_h_(c->dst_off);
                const int32_t dty_first = d_y0 / th;
                const int32_t dty_last  = (d_y1 - 1) / th;
                const int32_t dtx_first = d_x0 / tw;
                const int32_t dtx_last  = (d_x1 - 1) / tw;

                // v3.7.50 (Engine 44v3): Hoist destination TileAcc::Seek OUTSIDE the 2x2 (sty, stx)
                // unaligned-pan loop! Cuts destination RW spinlocks 4x on diagonal pan, replaces
                // fn_is_tile_alloc_ calls with 2-insn inline TileEntry reads, skips all-empty
                // dest tiles in 10ns, AND enables ScopedSkipSlabZero on full 256x256 interior tiles
                // even during diagonal pan (previously dst_full_valid was NEVER true on diagonal pan!).
                for (int32_t dty = dty_first; dty <= dty_last; ++dty) {
                    const int32_t dty0 = dty * th;
                    const int32_t iy0 = std::max<int32_t>(d_y0, dty0);
                    const int32_t iy1 = std::min<int32_t>(d_y1, dty0 + th);
                    if (iy1 <= iy0) continue;
                    const int32_t d_valid_h = std::min<int32_t>(th, d_oh - dty0);

                    const int32_t sy_lo = iy0 + off_y;
                    const int32_t sy_hi = iy1 + off_y;
                    const int32_t sty_first = sy_lo / th;
                    const int32_t sty_last  = (sy_hi - 1) / th;

                    for (int32_t dtx = dtx_first; dtx <= dtx_last; ++dtx) {
                        const int32_t dtx0 = dtx * tw;
                        const int32_t ix0 = std::max<int32_t>(d_x0, dtx0);
                        const int32_t ix1 = std::min<int32_t>(d_x1, dtx0 + tw);
                        if (ix1 <= ix0) continue;
                        const int32_t d_valid_w = std::min<int32_t>(tw, d_ow - dtx0);

                        const int32_t sx_lo = ix0 + off_x;
                        const int32_t sx_hi = ix1 + off_x;
                        const int32_t stx_first = sx_lo / tw;
                        const int32_t stx_last  = (sx_hi - 1) / tw;

                        // Inline check: if dst tile is unallocated AND all overlapping src tiles are
                        // unallocated, skip the entire destination tile with zero locks or allocations!
                        uint8_t* dst_te = get_tile_entry_inline(c->dst_off, ix0, iy0);
                        const bool dst_alloc = (dst_te && *reinterpret_cast<const uintptr_t*>(dst_te + 0x38) != 0u);
                        bool any_src_alloc = false;
                        if (!dst_alloc) {
                            for (int32_t sty = sty_first; sty <= sty_last && !any_src_alloc; ++sty) {
                                const int32_t rsy0 = std::max<int32_t>(sy_lo, sty * th);
                                const int32_t rsy1 = std::min<int32_t>(sy_hi, (sty + 1) * th);
                                if (rsy1 <= rsy0) continue;
                                for (int32_t stx = stx_first; stx <= stx_last; ++stx) {
                                    const int32_t rsx0 = std::max<int32_t>(sx_lo, stx * tw);
                                    const int32_t rsx1 = std::min<int32_t>(sx_hi, (stx + 1) * tw);
                                    if (rsx1 <= rsx0) continue;
                                    uint8_t* src_te = get_tile_entry_inline(c->src_off, rsx0, rsy0);
                                    if (src_te && *reinterpret_cast<const uintptr_t*>(src_te + 0x38) != 0u) {
                                        any_src_alloc = true;
                                        break;
                                    }
                                }
                            }
                            if (!any_src_alloc) continue;
                        }

                        // Seek destination tile ONCE for all 1..4 source sub-rects (guaranteed 100%
                        // coverage of [ix0..ix1) x [iy0..iy1) since every piece copies or fills!).
                        const bool dst_full_valid = (tw == 256 && th == 256 &&
                            ix0 == dtx0 && iy0 == dty0 &&
                            (ix1 - ix0) == d_valid_w && (iy1 - iy0) == d_valid_h);
                        int32_t dmv_ok = 0;
                        if (dst_full_valid && d_valid_w == 256 && d_valid_h == 256) {
                            ScopedSkipSlabZero skip_zero(327680u, true);
                            dmv_ok = s->fn_move_to_(dacc, ix0, iy0);
                            if (dmv_ok == 0) ScopedSkipSlabZero::restore_zero_if_skipped();
                        } else if (tw == 256 && th == 256 && d_valid_h > 0 && d_valid_h < 256) {
                            ScopedPartialRowSlabZero part_zero(327680u, static_cast<uint32_t>(d_valid_h), true);
                            dmv_ok = s->fn_move_to_(dacc, ix0, iy0);
                        } else {
                            dmv_ok = s->fn_move_to_(dacc, ix0, iy0);
                        }
                        if (dmv_ok == 0) {
                            c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                            s->fn_acc_dtor_(sacc);
                            s->fn_acc_dtor_(dacc);
                            return;
                        }
                        uint8_t* const da_base = s->fn_acc_alpha_(dacc);
                        uint8_t* const dr_base = s->fn_acc_rgb_(dacc);

                        for (int32_t sty = sty_first; sty <= sty_last; ++sty) {
                            const int32_t rsy0 = std::max<int32_t>(sy_lo, sty * th);
                            const int32_t rsy1 = std::min<int32_t>(sy_hi, (sty + 1) * th);
                            const int32_t rh   = rsy1 - rsy0;
                            if (rh <= 0) continue;
                            const int32_t rdy0   = rsy0 - off_y;
                            const ptrdiff_t dy_o = static_cast<ptrdiff_t>(rdy0 - iy0);

                            for (int32_t stx = stx_first; stx <= stx_last; ++stx) {
                                const int32_t rsx0 = std::max<int32_t>(sx_lo, stx * tw);
                                const int32_t rsx1 = std::min<int32_t>(sx_hi, (stx + 1) * tw);
                                const int32_t rw   = rsx1 - rsx0;
                                if (rw <= 0) continue;
                                const int32_t rdx0   = rsx0 - off_x;
                                const ptrdiff_t dx_o = static_cast<ptrdiff_t>(rdx0 - ix0);

                                uint8_t* const da = da_base ? (da_base + dy_o * d_astr + dx_o) : nullptr;
                                uint8_t* const dr = dr_base ? (dr_base + dy_o * d_rstr + dx_o * 4) : nullptr;

                                uint8_t* src_te = get_tile_entry_inline(c->src_off, rsx0, rsy0);
                                if (!src_te || *reinterpret_cast<const uintptr_t*>(src_te + 0x38) == 0u) {
                                    if (da) fill_rect_rows_avx2(da, d_astr, c->src_def_alpha, rw, rh);
                                    if (dr) fill_rect_rows_avx2(dr, d_rstr, 0xFFu, rw * 4, rh);
                                    continue;
                                }

                                if (s->fn_move_to_(sacc, rsx0, rsy0) == 0) {
                                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                                    s->fn_acc_dtor_(sacc);
                                    s->fn_acc_dtor_(dacc);
                                    return;
                                }
                                const uint8_t* sa = s->fn_acc_alpha_(sacc);
                                const uint8_t* sr = s->fn_acc_rgb_(sacc);
                                if (da && sa) copy_rect_rows_avx2(da, d_astr, sa, s_astr, rw, rh);
                                if (dr && sr) copy_rect_rows_avx2(dr, d_rstr, sr, s_rstr, rw * 4, rh);
                            }
                        }
                    }
                }

                s->fn_acc_dtor_(sacc);
                s->fn_acc_dtor_(dacc);
            };

            bool did_mt = false;
            if (nb >= 2) {
                did_mt = pool.dispatch(nb, run_direct_band, &dctx, max_threads);
            } else {
                run_direct_band(&dctx, 0);
            }
            int32_t final_rc = 1;
            const uint32_t fails = dctx.fail_mask.load(std::memory_order_acquire);
            if (fails != 0) {
                for (int32_t i = 0; i < nb; ++i) {
                    if (fails & (1u << static_cast<uint32_t>(i))) {
                        const int32_t dx = bx0[i] - adj_dx;
                        const int32_t bw = bx1[i] - bx0[i];
                        const int32_t dy = by0[i] - adj_dy;
                        const int32_t bh = by1[i] - by0[i];
                        if (orig(dst_off, bx0[i], by0[i], bw, bh,
                                 src_off, adj_sx + dx, adj_sy + dy, copy_flags) == 0) {
                            final_rc = 0;
                        }
                    }
                }
            }
            if (track && (did_mt || fails == 0)) {
                stats.copy_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
                stats.copy_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
            }
            return final_rc;
        }

        if (!want_mt || tile_h < 64) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y, copy_flags);
        }

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, static_cast<uint32_t>(kMaxBands)));
        const int32_t nb = split_tile_aligned_bands(adj_dy, adj_dy + adj_h, tile_h, req_bands, by0, by1);
        if (nb < 2) {
            return orig(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y, copy_flags);
        }

        struct CopyCtx {
            PWOffCopyRectSimpleFn orig;
            void*                 dst_off;
            int32_t               adj_dx, adj_dy, adj_w;
            void*                 src_off;
            int32_t               adj_sx, adj_sy;
            uint32_t              copy_flags;
            const int32_t*        by0;
            const int32_t*        by1;
            std::atomic<uint32_t> fail_mask{0};
        } ctx{
            orig, dst_off, adj_dx, adj_dy, adj_w, src_off, adj_sx, adj_sy, copy_flags, by0, by1
        };

        const bool did_mt = pool.dispatch(
            nb,
            [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<CopyCtx*>(p);
                const int32_t dy = c->by0[idx] - c->adj_dy;
                const int32_t bh = c->by1[idx] - c->by0[idx];
                if (c->orig(c->dst_off, c->adj_dx, c->by0[idx], c->adj_w, bh,
                            c->src_off, c->adj_sx, c->adj_sy + dy, c->copy_flags) == 0) {
                    c->fail_mask.fetch_or(1u << static_cast<uint32_t>(idx), std::memory_order_relaxed);
                }
            },
            &ctx,
            max_threads
        );

        int32_t final_rc = 1;
        const uint32_t fails = ctx.fail_mask.load(std::memory_order_acquire);
        if (fails != 0) {
            for (int32_t i = 0; i < nb; ++i) {
                if (fails & (1u << static_cast<uint32_t>(i))) {
                    const int32_t dy = by0[i] - adj_dy;
                    const int32_t bh = by1[i] - by0[i];
                    if (orig(dst_off, adj_dx, by0[i], adj_w, bh,
                             src_off, adj_sx, adj_sy + dy, copy_flags) == 0) {
                        final_rc = 0;
                    }
                }
            }
        }
        if (track && did_mt) {
            stats.copy_rect_mt_calls.fetch_add(1, std::memory_order_relaxed);
            stats.copy_rect_mt_bands.fetch_add(static_cast<uint64_t>(nb), std::memory_order_relaxed);
        }
        return final_rc;
    }

    // ------------------------------------------------------------------------
    // ENGINE 40v2: Fast Tile-Coherent Overlay DrawPixel (0x141AE6B10)
    // Handles BOTH use_alpha_blend != 0 (0x14341AC20) AND use_alpha_blend == 0
    // (0x14341CDA0 solid BGRA dword write — which was half of all DrawPixel CPU!).
    // ------------------------------------------------------------------------
    void draw_overlay_pixel_fast(
        DrawOverlayPixelFn orig,
        void*              tile_acc,
        int32_t            x,
        int32_t            y,
        int32_t            thickness,
        int32_t            step_x,
        int32_t            step_y,
        const int32_t*     clip_rc,
        const uint8_t*     rgb_color,
        const uint8_t*     alpha_color,
        int32_t            use_alpha_blend,
        TurboStats&        stats,
        bool               track
    ) const noexcept {
        if (!tile_acc || !clip_rc) {
            orig(tile_acc, x, y, thickness, step_x, step_y, clip_rc, rgb_color, alpha_color, use_alpha_blend);
            return;
        }

        const int32_t cx0 = clip_rc[0];
        const int32_t cy0 = clip_rc[1];
        const int32_t cx1 = clip_rc[2];
        const int32_t cy1 = clip_rc[3];

        if (thickness == 1) {
            if (x < cx0 || x >= cx1 || y < cy0 || y >= cy1) {
                if (track) stats.overlay_pixel_clipped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }

        auto* cur = reinterpret_cast<PWTileCursorView*>(reinterpret_cast<uint8_t*>(tile_acc) + 0x38);
        if (!rgb_color || !fn_move_to_ ||
            cur->bpc != 1 || (cur->fmt_flags & 0x21u) != 0x21u ||
            cur->rgb_bpp != 4 || cur->alpha_bpp != 1) {
            orig(tile_acc, x, y, thickness, step_x, step_y, clip_rc, rgb_color, alpha_color, use_alpha_blend);
            return;
        }

        uint8_t a = 0xFFu;
        if (use_alpha_blend != 0) {
            if (!alpha_color) {
                orig(tile_acc, x, y, thickness, step_x, step_y, clip_rc, rgb_color, alpha_color, use_alpha_blend);
                return;
            }
            a = alpha_color[3];
            if (a == 0u) return;
        }
        const uint8_t  r = rgb_color[3];
        const uint8_t  g = rgb_color[7];
        const uint8_t  b = rgb_color[11];
        const uint32_t bgra_ff = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                 (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);

        uint64_t fast_hits   = 0;
        uint64_t tile_misses = 0;

        auto plot_one = [&](int32_t px, int32_t py) noexcept {
            if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) return;
            uint8_t* rgb = nullptr;
            uint8_t* alp = nullptr;
            if (cur->tile_base &&
                px >= cur->tile_x0 && px < cur->tile_x1 &&
                py >= cur->tile_y0 && py < cur->tile_y1) {
                const int64_t lx = static_cast<int64_t>(px - cur->tile_x0);
                const int64_t ly = static_cast<int64_t>(py - cur->tile_y0);
                alp = cur->tile_base + ly * cur->alpha_stride + lx;
                rgb = cur->tile_base + cur->rgb_offset + ly * cur->rgb_stride + (lx << 2);
                ++fast_hits;
            } else {
                if (fn_move_to_(tile_acc, px, py) == 0 || !cur->cur_rgb_ptr || !cur->cur_alpha_ptr) return;
                rgb = cur->cur_rgb_ptr;
                alp = cur->cur_alpha_ptr;
                ++tile_misses;
            }
            if (use_alpha_blend == 0) {
                write_overlay_pixel_solid_u8(rgb, alp, bgra_ff);
            } else {
                blend_overlay_pixel_u8(rgb, alp, r, g, b, a);
            }
        };

        if (thickness == 1) {
            plot_one(x, y);
        } else {
            for (int32_t k = 1; k <= thickness; ++k) {
                const int32_t half = static_cast<int32_t>(static_cast<uint32_t>(k) >> 1);
                const int32_t ox = half * step_x;
                const int32_t oy = half * step_y;
                if (k & 1) {
                    plot_one(x - ox, y - oy);
                } else {
                    plot_one(x + ox, y + oy);
                }
            }
        }

        if (track) {
            if (fast_hits > 0) stats.overlay_pixel_fast_hits.fetch_add(fast_hits, std::memory_order_relaxed);
            if (tile_misses > 0) stats.overlay_pixel_tile_switches.fetch_add(tile_misses, std::memory_order_relaxed);
        }
    }

    // ------------------------------------------------------------------------
    // ENGINE 45 (v3.5.2): Inline Tile-Coherent Overlay DrawLine (0x141AE4730)
    // Eliminates ALL per-pixel 10-arg DrawPixel calls + MoveTo calls along
    // every 3D grid line, perspective ruler, canvas grid, and crop border!
    // ------------------------------------------------------------------------
    void draw_overlay_line_fast(
        DrawOverlayLineFn orig,
        void*             canvas_ctx,
        void*             tile_acc,
        const double*     pt0,
        const double*     pt1,
        const int32_t*    clip_rc,
        int32_t           thickness,
        const uint8_t*    rgb_color,
        const uint8_t*    alpha_color,
        TurboStats&       stats,
        bool              track
    ) const noexcept {
        if (!canvas_ctx || !tile_acc || !pt0 || !pt1 || !clip_rc || !rgb_color || !alpha_color ||
            !fn_move_to_ || !fn_clip_line_) {
            orig(canvas_ctx, tile_acc, pt0, pt1, clip_rc, thickness, rgb_color, alpha_color);
            return;
        }
        // Match 0x141AE4750: cmp qword ptr [rcx+0x128], 0
        if (*reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(canvas_ctx) + 0x128) == nullptr) {
            return;
        }
        const uint8_t a = alpha_color[3];
        if (a == 0u) return;

        auto* cur = reinterpret_cast<PWTileCursorView*>(reinterpret_cast<uint8_t*>(tile_acc) + 0x38);
        if (cur->bpc != 1 || (cur->fmt_flags & 0x21u) != 0x21u ||
            cur->rgb_bpp != 4 || cur->alpha_bpp != 1 || thickness < 1) {
            orig(canvas_ctx, tile_acc, pt0, pt1, clip_rc, thickness, rgb_color, alpha_color);
            return;
        }

        const bool     use_blend = (a < 0xFFu);
        const uint8_t  r = rgb_color[3];
        const uint8_t  g = rgb_color[7];
        const uint8_t  b = rgb_color[11];
        const uint32_t bgra_ff = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                 (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);

        const int32_t cx0 = clip_rc[0];
        const int32_t cy0 = clip_rc[1];
        const int32_t cx1 = clip_rc[2];
        const int32_t cy1 = clip_rc[3];

        uint64_t fast_hits   = 0;
        uint64_t tile_misses = 0;

        // v3.5.3 Engine 45v2: Pull tile cursor fields into local registers & force-inline
        // pixel writes! Live v3.5.2 profiling showed non-inlined lambda calls accounted for
        // 19.0% of UI CPU across 253M overlay pixels -> register-cached inlining cuts ~3-4x!
        uint8_t* tbase   = cur->tile_base;
        int32_t  tx0     = cur->tile_x0;
        int32_t  ty0     = cur->tile_y0;
        int32_t  tx1     = cur->tile_x1;
        int32_t  ty1     = cur->tile_y1;
        int64_t  rgb_off = static_cast<int64_t>(cur->rgb_offset);
        int64_t  rgb_str = static_cast<int64_t>(cur->rgb_stride);
        int64_t  alp_str = static_cast<int64_t>(cur->alpha_stride);
        uint8_t* rgb_base = tbase ? (tbase + rgb_off) : nullptr;

        auto refresh_tile = [&](int32_t px, int32_t py) noexcept -> bool {
            if (fn_move_to_(tile_acc, px, py) == 0 || !cur->tile_base) {
                tbase = nullptr;
                rgb_base = nullptr;
                return false;
            }
            tbase    = cur->tile_base;
            tx0      = cur->tile_x0;
            ty0      = cur->tile_y0;
            tx1      = cur->tile_x1;
            ty1      = cur->tile_y1;
            rgb_off  = static_cast<int64_t>(cur->rgb_offset);
            rgb_str  = static_cast<int64_t>(cur->rgb_stride);
            alp_str  = static_cast<int64_t>(cur->alpha_stride);
            rgb_base = tbase + rgb_off;
            ++tile_misses;
            return true;
        };

        auto plot_single_solid = [&](int32_t px, int32_t py) noexcept {
            if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) return;
            if (!tbase || px < tx0 || px >= tx1 || py < ty0 || py >= ty1) {
                if (!refresh_tile(px, py)) return;
            } else {
                ++fast_hits;
            }
            const int64_t lx = static_cast<int64_t>(px - tx0);
            const int64_t ly = static_cast<int64_t>(py - ty0);
            *(tbase + ly * alp_str + lx) = 0xFFu;
            *reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2)) = bgra_ff;
        };

        auto plot_single_blend = [&](int32_t px, int32_t py) noexcept {
            if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) return;
            if (!tbase || px < tx0 || px >= tx1 || py < ty0 || py >= ty1) {
                if (!refresh_tile(px, py)) return;
            } else {
                ++fast_hits;
            }
            const int64_t lx = static_cast<int64_t>(px - tx0);
            const int64_t ly = static_cast<int64_t>(py - ty0);
            uint8_t* alp = tbase + ly * alp_str + lx;
            uint8_t* rgb = rgb_base + ly * rgb_str + (lx << 2);
            blend_overlay_pixel_u8(rgb, alp, r, g, b, a);
        };

        auto plot_thick = [&](int32_t x, int32_t y, int32_t step_x, int32_t step_y) noexcept {
            if (thickness == 1) {
                if (!use_blend) plot_single_solid(x, y);
                else            plot_single_blend(x, y);
                return;
            }
            if (!use_blend) {
                for (int32_t k = 1; k <= thickness; ++k) {
                    const int32_t half = static_cast<int32_t>(static_cast<uint32_t>(k) >> 1);
                    const int32_t ox = half * step_x;
                    const int32_t oy = half * step_y;
                    if (k & 1) plot_single_solid(x - ox, y - oy);
                    else       plot_single_solid(x + ox, y + oy);
                }
            } else {
                for (int32_t k = 1; k <= thickness; ++k) {
                    const int32_t half = static_cast<int32_t>(static_cast<uint32_t>(k) >> 1);
                    const int32_t ox = half * step_x;
                    const int32_t oy = half * step_y;
                    if (k & 1) plot_single_blend(x - ox, y - oy);
                    else       plot_single_blend(x + ox, y + oy);
                }
            }
        };

        // Degenerate point check (exact match to 0x141AE4792..0x141AE486B)
        constexpr double kEps = 1e-8;
        if (pt0[0] >= pt1[0] - kEps && pt0[0] <= pt1[0] + kEps &&
            pt0[1] >= pt1[1] - kEps && pt0[1] <= pt1[1] + kEps) {
            plot_thick(csp_line_floor_eps(pt0[0]), csp_line_floor_eps(pt0[1]), 0, 1);
            if (track) {
                stats.overlay_line_fast_calls.fetch_add(1, std::memory_order_relaxed);
                if (fast_hits > 0) stats.overlay_pixel_fast_hits.fetch_add(fast_hits, std::memory_order_relaxed);
                if (tile_misses > 0) stats.overlay_pixel_tile_switches.fetch_add(tile_misses, std::memory_order_relaxed);
            }
            return;
        }

        // Exact CSP line clip (0x141AE1060)
        double clipped[4]{};
        if (fn_clip_line_(pt0, pt1, clip_rc, thickness, clipped) == 0) {
            return;
        }

        const double x0 = clipped[0], y0 = clipped[1];
        const double x1 = clipped[2], y1 = clipped[3];
        const double dx = x1 - x0;
        const double dy = y1 - y0;

        if (std::fabs(dx) >= std::fabs(dy)) {
            // X-major exact match to 0x141AE4929..0x141AE4AAA
            double sx, sy, ex, ey;
            if (dx > 0.0) { sx = x0; sy = y0; ex = x1; ey = y1; }
            else          { sx = x1; sy = y1; ex = x0; ey = y0; }
            int32_t ix = csp_line_floor_eps(sx);
            const int32_t ix_end = csp_line_floor_eps(ex);
            if (ix == ix_end) {
                plot_thick(ix, csp_line_floor_eps((sy + ey) * 0.5), 0, 1);
            } else if (thickness == 1 && !use_blend) {
                // Ultra-fast zero-call register-resident X-major solid loop (99% of 3D grids & rulers!)
                const double slope = dy / dx;
                double cur_y = sy;
                double next_y = (static_cast<double>(ix + 1) - sx) * slope + sy;
                while (ix < ix_end) {
                    const int32_t py = csp_line_floor_eps((cur_y + next_y) * 0.5);
                    if (ix >= cx0 && ix < cx1 && py >= cy0 && py < cy1) {
                        if (!tbase || ix < tx0 || ix >= tx1 || py < ty0 || py >= ty1) {
                            if (refresh_tile(ix, py)) {
                                const int64_t lx = static_cast<int64_t>(ix - tx0);
                                const int64_t ly = static_cast<int64_t>(py - ty0);
                                *(tbase + ly * alp_str + lx) = 0xFFu;
                                *reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2)) = bgra_ff;
                            }
                        } else {
                            const int64_t lx = static_cast<int64_t>(ix - tx0);
                            const int64_t ly = static_cast<int64_t>(py - ty0);
                            *(tbase + ly * alp_str + lx) = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2)) = bgra_ff;
                            ++fast_hits;
                        }
                    }
                    ++ix;
                    cur_y = next_y;
                    next_y += slope;
                }
                if (ex > static_cast<double>(ix_end)) {
                    const double end_y = (ex - static_cast<double>(ix_end)) * slope + cur_y;
                    plot_single_solid(ix, csp_line_floor_eps((cur_y + end_y) * 0.5));
                }
            } else {
                const double slope = dy / dx;
                double cur_y = sy;
                double next_y = (static_cast<double>(ix + 1) - sx) * slope + sy;
                while (ix < ix_end) {
                    plot_thick(ix, csp_line_floor_eps((cur_y + next_y) * 0.5), 0, 1);
                    ++ix;
                    cur_y = next_y;
                    next_y += slope;
                }
                if (ex > static_cast<double>(ix_end)) {
                    const double end_y = (ex - static_cast<double>(ix_end)) * slope + cur_y;
                    plot_thick(ix, csp_line_floor_eps((cur_y + end_y) * 0.5), 0, 1);
                }
            }
        } else {
            // Y-major exact match to 0x141AE4AAF..0x141AE4C2E
            double sx, sy, ex, ey;
            if (dy > 0.0) { sx = x0; sy = y0; ex = x1; ey = y1; }
            else          { sx = x1; sy = y1; ex = x0; ey = y0; }
            int32_t iy = csp_line_floor_eps(sy);
            const int32_t iy_end = csp_line_floor_eps(ey);
            if (iy == iy_end) {
                plot_thick(csp_line_floor_eps((sx + ex) * 0.5), iy, 1, 0);
            } else if (thickness == 1 && !use_blend) {
                // Ultra-fast zero-call register-resident Y-major solid loop
                const double inv_slope = dx / dy;
                double cur_x = sx;
                double next_x = (static_cast<double>(iy + 1) - sy) * inv_slope + sx;
                while (iy < iy_end) {
                    const int32_t px = csp_line_floor_eps((cur_x + next_x) * 0.5);
                    if (px >= cx0 && px < cx1 && iy >= cy0 && iy < cy1) {
                        if (!tbase || px < tx0 || px >= tx1 || iy < ty0 || iy >= ty1) {
                            if (refresh_tile(px, iy)) {
                                const int64_t lx = static_cast<int64_t>(px - tx0);
                                const int64_t ly = static_cast<int64_t>(iy - ty0);
                                *(tbase + ly * alp_str + lx) = 0xFFu;
                                *reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2)) = bgra_ff;
                            }
                        } else {
                            const int64_t lx = static_cast<int64_t>(px - tx0);
                            const int64_t ly = static_cast<int64_t>(iy - ty0);
                            *(tbase + ly * alp_str + lx) = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2)) = bgra_ff;
                            ++fast_hits;
                        }
                    }
                    ++iy;
                    cur_x = next_x;
                    next_x += inv_slope;
                }
                if (ey > static_cast<double>(iy_end)) {
                    const double end_x = (ey - static_cast<double>(iy_end)) * inv_slope + cur_x;
                    plot_single_solid(csp_line_floor_eps((cur_x + end_x) * 0.5), iy);
                }
            } else {
                const double inv_slope = dx / dy;
                double cur_x = sx;
                double next_x = (static_cast<double>(iy + 1) - sy) * inv_slope + sx;
                while (iy < iy_end) {
                    plot_thick(csp_line_floor_eps((cur_x + next_x) * 0.5), iy, 1, 0);
                    ++iy;
                    cur_x = next_x;
                    next_x += inv_slope;
                }
                if (ey > static_cast<double>(iy_end)) {
                    const double end_x = (ey - static_cast<double>(iy_end)) * inv_slope + cur_x;
                    plot_thick(csp_line_floor_eps((cur_x + end_x) * 0.5), iy, 1, 0);
                }
            }
        }

        if (track) {
            thread_local uint32_t tl_ol_calls = 0;
            thread_local uint64_t tl_ol_hits  = 0;
            thread_local uint64_t tl_ol_sw    = 0;
            ++tl_ol_calls;
            tl_ol_hits += fast_hits;
            tl_ol_sw   += tile_misses;
            if (tl_ol_calls >= 256u) {
                stats.overlay_line_fast_calls.fetch_add(tl_ol_calls, std::memory_order_relaxed);
                if (tl_ol_hits > 0) stats.overlay_pixel_fast_hits.fetch_add(tl_ol_hits, std::memory_order_relaxed);
                if (tl_ol_sw > 0)   stats.overlay_pixel_tile_switches.fetch_add(tl_ol_sw, std::memory_order_relaxed);
                tl_ol_calls = 0;
                tl_ol_hits  = 0;
                tl_ol_sw    = 0;
            }
        }
    }

    // ------------------------------------------------------------------------
    // ENGINE 46v2 (v3.5.10): Register-Cached Zero-Mul + AVX2 Span Overlay DrawIntLine (0x141AE4080)
    // Eliminates per-pixel MoveTo + SetPixelSolid/Blend + 4x color-getter calls
    // AND (v3.5.10) eliminates per-pixel imul/9x bounds checks on 909M+ overlay pixels
    // via AVX2 horizontal spans, 4x unrolled vertical spans, intersected clip+tile
    // safe-box pointer-stepping Bresenham loops, and 256-line TLS-batched stats!
    // Exact Bresenham parity with 0x141AE4080..0x141AE471F.
    // ------------------------------------------------------------------------
    void draw_overlay_int_line_fast(
        DrawOverlayIntLineFn orig,
        void*                canvas_ctx,
        void*                tile_acc,
        uint64_t             pt0_xy,
        uint64_t             pt1_xy,
        const int32_t*       clip_rc,
        int32_t              thickness,
        const uint8_t*       rgb_color,
        const uint8_t*       alpha_color,
        TurboStats&          stats,
        bool                 track
    ) const noexcept {
        if (!canvas_ctx || *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(canvas_ctx) + 0x128) == nullptr) {
            return;
        }
        if (!tile_acc || !clip_rc || !rgb_color || !alpha_color || !fn_move_to_ || !fn_clip_line_) {
            orig(canvas_ctx, tile_acc, pt0_xy, pt1_xy, clip_rc, thickness, rgb_color, alpha_color);
            return;
        }

        const uint8_t a = alpha_color[3];
        if (a == 0u) return;

        auto* cur = reinterpret_cast<PWTileCursorView*>(reinterpret_cast<uint8_t*>(tile_acc) + 0x38);
        if (cur->bpc != 1 || (cur->fmt_flags & 0x21u) != 0x21u || cur->rgb_bpp != 4 || cur->alpha_bpp != 1) {
            orig(canvas_ctx, tile_acc, pt0_xy, pt1_xy, clip_rc, thickness, rgb_color, alpha_color);
            return;
        }

        const int32_t in_x0 = static_cast<int32_t>(pt0_xy & 0xFFFFFFFFULL);
        const int32_t in_y0 = static_cast<int32_t>(pt0_xy >> 32);
        const int32_t in_x1 = static_cast<int32_t>(pt1_xy & 0xFFFFFFFFULL);
        const int32_t in_y1 = static_cast<int32_t>(pt1_xy >> 32);

        const int32_t cx0 = clip_rc[0];
        const int32_t cy0 = clip_rc[1];
        const int32_t cx1 = clip_rc[2];
        const int32_t cy1 = clip_rc[3];
        if (cx0 >= cx1 || cy0 >= cy1) return;

        int32_t x, y, ex, ey;
        if (thickness == 1 && (in_x0 == in_x1 || in_y0 == in_y1)) {
            // Fast 0-double integer 1D clip for axis-aligned ruler/timeline/UI lines!
            if (in_y0 == in_y1) {
                if (in_y0 < cy0 || in_y0 >= cy1) return;
                int32_t lo = (in_x0 < in_x1) ? in_x0 : in_x1;
                int32_t hi = (in_x0 < in_x1) ? in_x1 : in_x0;
                if (hi < cx0 || lo >= cx1) return;
                if (lo < cx0) lo = cx0;
                if (hi >= cx1) hi = cx1 - 1;
                x = lo; ex = hi; y = in_y0; ey = in_y0;
            } else {
                if (in_x0 < cx0 || in_x0 >= cx1) return;
                int32_t lo = (in_y0 < in_y1) ? in_y0 : in_y1;
                int32_t hi = (in_y0 < in_y1) ? in_y1 : in_y0;
                if (hi < cy0 || lo >= cy1) return;
                if (lo < cy0) lo = cy0;
                if (hi >= cy1) hi = cy1 - 1;
                x = in_x0; ex = in_x0; y = lo; ey = hi;
            }
        } else {
            const double dp0[2] = { static_cast<double>(in_x0), static_cast<double>(in_y0) };
            const double dp1[2] = { static_cast<double>(in_x1), static_cast<double>(in_y1) };
            double clipped[4]{};
            if (fn_clip_line_(dp0, dp1, clip_rc, thickness, clipped) == 0) {
                return;
            }
            x  = csp_int_line_round(clipped[0]);
            y  = csp_int_line_round(clipped[1]);
            ex = csp_int_line_round(clipped[2]);
            ey = csp_int_line_round(clipped[3]);
        }

        const int32_t step_x = (ex < x) ? -1 : ((ex != x) ? 1 : 0);
        const int32_t step_y = (ey < y) ? -1 : ((ey != y) ? 1 : 0);
        const int32_t dx = ex - x;
        const int32_t dy = ey - y;
        const int32_t adx = (dx < 0) ? -dx : dx;
        const int32_t ady = (dy < 0) ? -dy : dy;

        const bool    y_major = (ady > adx);
        int32_t       major   = y_major ? ady : adx;
        const int32_t minor   = y_major ? adx : ady;
        const int32_t err_neg = minor * 2;
        const int32_t err_pos = (minor - major) * 2;
        int32_t       err     = err_neg - major;
        if (major == 0 && minor == 0) {
            major = 1; // exact match to 0x141AE42BC (plots 2 iterations on single point, safe & identical!)
        } else if (major < 0) {
            return;
        }
        const int32_t total_iters = major + 1;

        const uint8_t  r = rgb_color[3];
        const uint8_t  g = rgb_color[7];
        const uint8_t  b = rgb_color[11];
        const uint32_t bgra_ff = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                 (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        const bool is_solid = (a == 0xFFu);

        uint8_t* tbase    = cur->tile_base;
        int32_t  tx0      = cur->tile_x0;
        int32_t  ty0      = cur->tile_y0;
        int32_t  tx1      = cur->tile_x1;
        int32_t  ty1      = cur->tile_y1;
        int64_t  rgb_str  = cur->rgb_stride;
        int64_t  alp_str  = cur->alpha_stride;
        uint8_t* rgb_base = tbase ? (tbase + cur->rgb_offset) : nullptr;

        uint64_t fast_hits   = 0;
        uint64_t tile_misses = 0;

        const auto* line_off = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tile_acc) + 0x08);
        const int32_t line_off_h = line_off ? *reinterpret_cast<const int32_t*>(line_off + 0x64) : 0;
        const int32_t line_tile_w = line_off ? *reinterpret_cast<const int32_t*>(line_off + 0xC0) : 0;
        const int32_t line_tile_h = line_off ? *reinterpret_cast<const int32_t*>(line_off + 0xC4) : 0;

        auto refresh_tile = [&](int32_t px, int32_t py) noexcept -> bool {
            int32_t mv_ok = 0;
            if (line_tile_w == 256 && line_tile_h == 256 && line_off_h > 0) {
                const int32_t tile_y_al = py & ~255;
                const int32_t valid_h = std::min<int32_t>(256, line_off_h - tile_y_al);
                if (valid_h > 0 && valid_h < 256) {
                    ScopedPartialRowSlabZero part_zero(327680u, static_cast<uint32_t>(valid_h), true);
                    mv_ok = fn_move_to_(tile_acc, px, py);
                } else {
                    mv_ok = fn_move_to_(tile_acc, px, py);
                }
            } else {
                mv_ok = fn_move_to_(tile_acc, px, py);
            }
            if (mv_ok == 0 || !cur->cur_rgb_ptr || !cur->cur_alpha_ptr) return false;
            tbase    = cur->tile_base;
            tx0      = cur->tile_x0;
            ty0      = cur->tile_y0;
            tx1      = cur->tile_x1;
            ty1      = cur->tile_y1;
            rgb_str  = cur->rgb_stride;
            alp_str  = cur->alpha_stride;
            rgb_base = tbase ? (tbase + cur->rgb_offset) : nullptr;
            ++tile_misses;
            return true;
        };

        auto plot_pt = [&](int32_t px, int32_t py) noexcept {
            if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) return;
            if (!tbase || px < tx0 || px >= tx1 || py < ty0 || py >= ty1) {
                if (!refresh_tile(px, py)) return;
                if (is_solid) {
                    *cur->cur_alpha_ptr = 0xFFu;
                    *reinterpret_cast<uint32_t*>(cur->cur_rgb_ptr) = bgra_ff;
                } else {
                    blend_overlay_pixel_u8(cur->cur_rgb_ptr, cur->cur_alpha_ptr, r, g, b, a);
                }
                return;
            }
            const int64_t lx = static_cast<int64_t>(px - tx0);
            const int64_t ly = static_cast<int64_t>(py - ty0);
            uint8_t* ap = tbase + ly * alp_str + lx;
            uint8_t* rp = rgb_base + ly * rgb_str + (lx << 2);
            if (is_solid) {
                *ap = 0xFFu;
                *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
            } else {
                blend_overlay_pixel_u8(rp, ap, r, g, b, a);
            }
            ++fast_hits;
        };

        // Ultra-fast axis-aligned solid span path (AVX2 horizontal + 4x unrolled vertical)
        if (thickness == 1 && is_solid && (ady == 0 || adx == 0) && major > 1) {
            if (ady == 0) {
                if (y >= cy0 && y < cy1) {
                    int32_t sx0 = (x < ex) ? x : ex;
                    int32_t sx1 = (x < ex) ? ex : x;
                    if (sx0 < cx0) sx0 = cx0;
                    if (sx1 >= cx1) sx1 = cx1 - 1;
                    int32_t px = sx0;
                    const __m256i v_ff   = _mm256_set1_epi8(-1);
                    const __m256i v_bgra = _mm256_set1_epi32(static_cast<int32_t>(bgra_ff));
                    while (px <= sx1) {
                        if (!tbase || px < tx0 || px >= tx1 || y < ty0 || y >= ty1) {
                            if (!refresh_tile(px, y)) break;
                        }
                        const int32_t run_end = (sx1 < tx1 - 1) ? sx1 : (tx1 - 1);
                        const int32_t cnt = run_end - px + 1;
                        if (cnt <= 0) break;
                        const int64_t ly = static_cast<int64_t>(y - ty0);
                        const int64_t lx = static_cast<int64_t>(px - tx0);
                        uint8_t*  ap = tbase + ly * alp_str + lx;
                        uint32_t* rp = reinterpret_cast<uint32_t*>(rgb_base + ly * rgb_str + (lx << 2));
                        // AVX2 32-byte alpha fill
                        int32_t k = 0;
                        for (; k + 32 <= cnt; k += 32) {
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(ap + k), v_ff);
                        }
                        if (k < cnt) std::memset(ap + k, 0xFF, static_cast<size_t>(cnt - k));
                        // AVX2 8-pixel (32-byte) RGBX fill
                        int32_t rk = 0;
                        for (; rk + 32 <= cnt; rk += 32) {
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + rk + 0),  v_bgra);
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + rk + 8),  v_bgra);
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + rk + 16), v_bgra);
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + rk + 24), v_bgra);
                        }
                        for (; rk + 8 <= cnt; rk += 8) {
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + rk), v_bgra);
                        }
                        for (; rk < cnt; ++rk) rp[rk] = bgra_ff;
                        fast_hits += static_cast<uint64_t>(cnt);
                        px = run_end + 1;
                    }
                }
            } else {
                if (x >= cx0 && x < cx1) {
                    int32_t sy0 = (y < ey) ? y : ey;
                    int32_t sy1 = (y < ey) ? ey : y;
                    if (sy0 < cy0) sy0 = cy0;
                    if (sy1 >= cy1) sy1 = cy1 - 1;
                    int32_t py = sy0;
                    while (py <= sy1) {
                        if (!tbase || x < tx0 || x >= tx1 || py < ty0 || py >= ty1) {
                            if (!refresh_tile(x, py)) break;
                        }
                        const int32_t run_end = (sy1 < ty1 - 1) ? sy1 : (ty1 - 1);
                        const int32_t cnt = run_end - py + 1;
                        if (cnt <= 0) break;
                        const int64_t lx = static_cast<int64_t>(x - tx0);
                        const int64_t ly = static_cast<int64_t>(py - ty0);
                        uint8_t* ap = tbase + ly * alp_str + lx;
                        uint8_t* rp = rgb_base + ly * rgb_str + (lx << 2);
                        int32_t k = 0;
                        for (; k + 4 <= cnt; k += 4) {
                            ap[0] = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ap += alp_str; rp += rgb_str;
                            ap[0] = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ap += alp_str; rp += rgb_str;
                            ap[0] = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ap += alp_str; rp += rgb_str;
                            ap[0] = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ap += alp_str; rp += rgb_str;
                        }
                        for (; k < cnt; ++k) {
                            *ap = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ap += alp_str;
                            rp += rgb_str;
                        }
                        fast_hits += static_cast<uint64_t>(cnt);
                        py = run_end + 1;
                    }
                }
            }
        } else if (thickness == 1 && !is_solid && (ady == 0 || adx == 0) && major > 1) {
            // Engine 57v3 (v3.7.47): AVX2 8-px/iter horizontal & 0-div vertical semi-transparent span path!
            // Eliminates 3.8% leaf CPU in blend_overlay_pixel_u8 during Timeline Pan (100% bit-exact to /255u!).
            const uint32_t inv = 255u - static_cast<uint32_t>(a);
            const uint32_t ua  = static_cast<uint32_t>(a);
            const uint32_t ra  = static_cast<uint32_t>(r) * ua;
            const uint32_t ga  = static_cast<uint32_t>(g) * ua;
            const uint32_t ba  = static_cast<uint32_t>(b) * ua;
            if (ady == 0) {
                if (y >= cy0 && y < cy1) {
                    int32_t sx0 = (x < ex) ? x : ex;
                    int32_t sx1 = (x < ex) ? ex : x;
                    if (sx0 < cx0) sx0 = cx0;
                    if (sx1 >= cx1) sx1 = cx1 - 1;
                    int32_t px = sx0;
                    const __m256i v_ff    = _mm256_set1_epi8(-1);
                    const __m256i v_zero  = _mm256_setzero_si256();
                    const __m256i v_ones  = _mm256_set1_epi16(1);
                    // Per-pixel u16 lanes: [B, G, R, X] -> inv=[inv, inv, inv, 255], add=[ba, ga, ra, 0]
                    // X lane computes (X * 255 + 0) / 255 == X (exact byte-3 preservation!)
                    const __m256i v_inv   = _mm256_setr_epi16(
                        static_cast<short>(inv), static_cast<short>(inv), static_cast<short>(inv), 255,
                        static_cast<short>(inv), static_cast<short>(inv), static_cast<short>(inv), 255,
                        static_cast<short>(inv), static_cast<short>(inv), static_cast<short>(inv), 255,
                        static_cast<short>(inv), static_cast<short>(inv), static_cast<short>(inv), 255);
                    const __m256i v_add   = _mm256_setr_epi16(
                        static_cast<short>(ba), static_cast<short>(ga), static_cast<short>(ra), 0,
                        static_cast<short>(ba), static_cast<short>(ga), static_cast<short>(ra), 0,
                        static_cast<short>(ba), static_cast<short>(ga), static_cast<short>(ra), 0,
                        static_cast<short>(ba), static_cast<short>(ga), static_cast<short>(ra), 0);
                    while (px <= sx1) {
                        if (!tbase || px < tx0 || px >= tx1 || y < ty0 || y >= ty1) {
                            if (!refresh_tile(px, y)) break;
                        }
                        const int32_t run_end = (sx1 < tx1 - 1) ? sx1 : (tx1 - 1);
                        const int32_t cnt = run_end - px + 1;
                        if (cnt <= 0) break;
                        const int64_t ly = static_cast<int64_t>(y - ty0);
                        const int64_t lx = static_cast<int64_t>(px - tx0);
                        uint8_t* ap = tbase + ly * alp_str + lx;
                        uint8_t* rp = rgb_base + ly * rgb_str + (lx << 2);
                        int32_t ak = 0;
                        for (; ak + 32 <= cnt; ak += 32) {
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(ap + ak), v_ff);
                        }
                        if (ak < cnt) std::memset(ap + ak, 0xFF, static_cast<size_t>(cnt - ak));
                        int32_t k = 0;
                        for (; k + 8 <= cnt; k += 8) {
                            const __m256i src8 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rp + k * 4));
                            const __m256i lo16 = _mm256_unpacklo_epi8(src8, v_zero);
                            const __m256i hi16 = _mm256_unpackhi_epi8(src8, v_zero);
                            const __m256i slo  = _mm256_add_epi16(_mm256_mullo_epi16(lo16, v_inv), v_add);
                            const __m256i shi  = _mm256_add_epi16(_mm256_mullo_epi16(hi16, v_inv), v_add);
                            // Exact x / 255u == (x + 1 + (x >> 8)) >> 8 for all x in [0..65025]!
                            const __m256i dlo  = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(slo, v_ones), _mm256_srli_epi16(slo, 8)), 8);
                            const __m256i dhi  = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(shi, v_ones), _mm256_srli_epi16(shi, 8)), 8);
                            const __m256i out8 = _mm256_packus_epi16(dlo, dhi);
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + k * 4), out8);
                        }
                        for (; k < cnt; ++k) {
                            uint8_t* p = rp + k * 4;
                            const uint32_t vb = p[0] * inv + ba;
                            const uint32_t vg = p[1] * inv + ga;
                            const uint32_t vr = p[2] * inv + ra;
                            p[0] = static_cast<uint8_t>((vb + 1u + (vb >> 8)) >> 8);
                            p[1] = static_cast<uint8_t>((vg + 1u + (vg >> 8)) >> 8);
                            p[2] = static_cast<uint8_t>((vr + 1u + (vr >> 8)) >> 8);
                        }
                        fast_hits += static_cast<uint64_t>(cnt);
                        px = run_end + 1;
                    }
                }
            } else {
                if (x >= cx0 && x < cx1) {
                    int32_t sy0 = (y < ey) ? y : ey;
                    int32_t sy1 = (y < ey) ? ey : y;
                    if (sy0 < cy0) sy0 = cy0;
                    if (sy1 >= cy1) sy1 = cy1 - 1;
                    int32_t py = sy0;
                    while (py <= sy1) {
                        if (!tbase || x < tx0 || x >= tx1 || py < ty0 || py >= ty1) {
                            if (!refresh_tile(x, py)) break;
                        }
                        const int32_t run_end = (sy1 < ty1 - 1) ? sy1 : (ty1 - 1);
                        const int32_t cnt = run_end - py + 1;
                        if (cnt <= 0) break;
                        const int64_t lx = static_cast<int64_t>(x - tx0);
                        const int64_t ly = static_cast<int64_t>(py - ty0);
                        uint8_t* ap = tbase + ly * alp_str + lx;
                        uint8_t* rp = rgb_base + ly * rgb_str + (lx << 2);
                        const ptrdiff_t pf_rgb = rgb_str * 4;
                        for (int32_t k = 0; k < cnt; ++k) {
                            if (k + 4 < cnt) {
                                _mm_prefetch(reinterpret_cast<const char*>(rp + pf_rgb), _MM_HINT_T0);
                            }
                            const uint32_t px = *reinterpret_cast<const uint32_t*>(rp);
                            const uint32_t vb = (px & 0xFFu) * inv + ba;
                            const uint32_t vg = ((px >> 8) & 0xFFu) * inv + ga;
                            const uint32_t vr = ((px >> 16) & 0xFFu) * inv + ra;
                            const uint32_t ob = (vb + 1u + (vb >> 8)) >> 8;
                            const uint32_t og = (vg + 1u + (vg >> 8)) >> 8;
                            const uint32_t or_ = (vr + 1u + (vr >> 8)) >> 8;
                            *reinterpret_cast<uint32_t*>(rp) =
                                (px & 0xFF000000u) | (or_ << 16) | (og << 8) | ob;
                            *ap = 0xFFu;
                            ap += alp_str;
                            rp += rgb_str;
                        }
                        fast_hits += static_cast<uint64_t>(cnt);
                        py = run_end + 1;
                    }
                }
            }
        } else if (thickness == 1 && is_solid) {
            // Engine 46v2: Zero-mul pointer-stepping solid Bresenham with intersected clip+tile safe box!
            const int64_t sx_alp = static_cast<int64_t>(step_x);
            const int64_t sx_rgb = static_cast<int64_t>(step_x) * 4LL;
            int32_t bx0 = 0, by0 = 0;
            uint32_t bw = 0, bh = 0;
            uint8_t* ap = nullptr;
            uint8_t* rp = nullptr;
            int64_t  sy_alp = 0, sy_rgb = 0;
            auto sync_box_and_ptrs = [&](int32_t px, int32_t py) noexcept -> bool {
                if (!tbase) { bw = bh = 0; return false; }
                bx0 = (cx0 > tx0) ? cx0 : tx0;
                by0 = (cy0 > ty0) ? cy0 : ty0;
                const int32_t bx1 = (cx1 < tx1) ? cx1 : tx1;
                const int32_t by1 = (cy1 < ty1) ? cy1 : ty1;
                if (bx1 <= bx0 || by1 <= by0) { bw = bh = 0; return false; }
                bw = static_cast<uint32_t>(bx1 - bx0);
                bh = static_cast<uint32_t>(by1 - by0);
                sy_alp = static_cast<int64_t>(step_y) * alp_str;
                sy_rgb = static_cast<int64_t>(step_y) * rgb_str;
                if (static_cast<uint32_t>(px - bx0) < bw && static_cast<uint32_t>(py - by0) < bh) {
                    const int64_t lx = static_cast<int64_t>(px - tx0);
                    const int64_t ly = static_cast<int64_t>(py - ty0);
                    ap = tbase + ly * alp_str + lx;
                    rp = rgb_base + ly * rgb_str + (lx << 2);
                    return true;
                }
                return false;
            };
            bool ptrs_valid = sync_box_and_ptrs(x, y);
            const int64_t maj_alp = y_major ? sy_alp : sx_alp;
            const int64_t maj_rgb = y_major ? sy_rgb : sx_rgb;
            const int64_t min_alp = y_major ? sx_alp : sy_alp;
            const int64_t min_rgb = y_major ? sx_rgb : sy_rgb;
            for (int32_t it = 0; it < total_iters; ++it) {
                if (ptrs_valid &&
                    static_cast<uint32_t>(x - bx0) < bw &&
                    static_cast<uint32_t>(y - by0) < bh) {
                    *ap = 0xFFu;
                    *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                    ++fast_hits;
                    if (err >= 0) {
                        if (!y_major) { y += step_y; ap += sy_alp; rp += sy_rgb; }
                        else          { x += step_x; ap += sx_alp; rp += sx_rgb; }
                        err += err_pos;
                    } else {
                        err += err_neg;
                    }
                    if (!y_major) { x += step_x; ap += sx_alp; rp += sx_rgb; }
                    else          { y += step_y; ap += sy_alp; rp += sy_rgb; }
                    continue;
                }
                if (x >= cx0 && x < cx1 && y >= cy0 && y < cy1) {
                    if (!tbase || x < tx0 || x >= tx1 || y < ty0 || y >= ty1) {
                        if (refresh_tile(x, y)) {
                            *cur->cur_alpha_ptr = 0xFFu;
                            *reinterpret_cast<uint32_t*>(cur->cur_rgb_ptr) = bgra_ff;
                            ptrs_valid = sync_box_and_ptrs(x, y);
                        } else {
                            ptrs_valid = false;
                        }
                    } else {
                        ptrs_valid = sync_box_and_ptrs(x, y);
                        if (ptrs_valid) {
                            *ap = 0xFFu;
                            *reinterpret_cast<uint32_t*>(rp) = bgra_ff;
                            ++fast_hits;
                        }
                    }
                } else {
                    ptrs_valid = false;
                }
                if (err >= 0) {
                    if (!y_major) y += step_y; else x += step_x;
                    if (ptrs_valid) { ap += min_alp; rp += min_rgb; }
                    err += err_pos;
                } else {
                    err += err_neg;
                }
                if (!y_major) x += step_x; else y += step_y;
                if (ptrs_valid) { ap += maj_alp; rp += maj_rgb; }
            }
        } else if (thickness == 1) {
            for (int32_t it = 0; it < total_iters; ++it) {
                if (x >= cx0 && x < cx1 && y >= cy0 && y < cy1) {
                    if (!tbase || x < tx0 || x >= tx1 || y < ty0 || y >= ty1) {
                        if (refresh_tile(x, y)) {
                            blend_overlay_pixel_u8(cur->cur_rgb_ptr, cur->cur_alpha_ptr, r, g, b, a);
                        }
                    } else {
                        const int64_t lx = static_cast<int64_t>(x - tx0);
                        const int64_t ly = static_cast<int64_t>(y - ty0);
                        uint8_t* ap = tbase + ly * alp_str + lx;
                        uint8_t* rp = rgb_base + ly * rgb_str + (lx << 2);
                        blend_overlay_pixel_u8(rp, ap, r, g, b, a);
                        ++fast_hits;
                    }
                }
                if (err >= 0) {
                    if (!y_major) y += step_y; else x += step_x;
                    err += err_pos;
                } else {
                    err += err_neg;
                }
                if (!y_major) x += step_x; else y += step_y;
            }
        } else {
            const int32_t perp_x = y_major ? 1 : 0;
            const int32_t perp_y = y_major ? 0 : 1;
            for (int32_t it = 0; it < total_iters; ++it) {
                for (int32_t k = 1; k <= thickness; ++k) {
                    const int32_t half = static_cast<int32_t>(static_cast<uint32_t>(k) >> 1);
                    const int32_t ox = half * perp_x;
                    const int32_t oy = half * perp_y;
                    if (k & 1) plot_pt(x - ox, y - oy);
                    else       plot_pt(x + ox, y + oy);
                }
                if (err >= 0) {
                    if (!y_major) y += step_y; else x += step_x;
                    err += err_pos;
                } else {
                    err += err_neg;
                }
                if (!y_major) x += step_x; else y += step_y;
            }
        }

        if (track) {
            thread_local uint32_t tl_il_calls = 0;
            thread_local uint64_t tl_il_hits  = 0;
            thread_local uint64_t tl_il_sw    = 0;
            ++tl_il_calls;
            tl_il_hits += fast_hits;
            tl_il_sw   += tile_misses;
            if (tl_il_calls >= 256u) {
                stats.overlay_int_line_calls.fetch_add(tl_il_calls, std::memory_order_relaxed);
                if (tl_il_hits > 0) stats.overlay_pixel_fast_hits.fetch_add(tl_il_hits, std::memory_order_relaxed);
                if (tl_il_sw > 0)   stats.overlay_pixel_tile_switches.fetch_add(tl_il_sw, std::memory_order_relaxed);
                tl_il_calls = 0;
                tl_il_hits  = 0;
                tl_il_sw    = 0;
            }
        }
    }

    // ------------------------------------------------------------------------
    // ENGINE 43v3 (v3.5.9): Cached-Vtable PropertyBag::GetInt32 (0x1405E34A0)
    // Eliminates 2x virtual type() + 2x CRT strcmp() + atomic loads on 32.5M+ calls
    // via thread-local vtable cache, branchless cmov RB-tree step, and 256-call
    // TLS-batched stats (cuts 99.6% of atomic bus locks!).
    // ------------------------------------------------------------------------
    __forceinline int32_t prop_bag_get_int32_fast(
        PropBagGetInt32Fn orig,
        const void*       bag,
        int32_t           key,
        int32_t*          out_val,
        TurboStats&       stats,
        bool              track
    ) const noexcept {
        if (!bag || !out_val) return orig(bag, key, out_val);
        const auto* head = *reinterpret_cast<const PropBagIntMapNode* const*>(
            reinterpret_cast<const uint8_t*>(bag) + 0x68
        );
        if (!head) return 0;

        static thread_local uint32_t tls_hits = 0;
        auto bump_hit = [&]() noexcept {
            if (!track) return;
            if (++tls_hits >= 4096u) {
                stats.prop_bag_int_fast_hits.fetch_add(tls_hits, std::memory_order_relaxed);
                tls_hits = 0;
            }
        };

        // Branchless cmov lower_bound walk matching 0x140623700
        const PropBagIntMapNode* cur = head->parent;
        const PropBagIntMapNode* res = head;
        while (cur->is_nil == 0) {
            const bool less = (cur->key < key);
            res = less ? res : cur;
            cur = less ? cur->right : cur->left;
        }
        if (res == head || key < res->key) {
            bump_hit();
            return 0;
        }

        void* holder = res->holder;
        if (!holder) {
            bump_hit();
            return 0;
        }

        void* vt = *reinterpret_cast<void* const*>(holder);
        // Single L1-cached RIP-relative atomic load (faster than gs:[58h] TLS lookup on 261M+ calls!)
        void* known_int_vt = int_holder_vtable_.load(std::memory_order_relaxed);
        if (known_int_vt != nullptr && vt == known_int_vt) {
            *out_val = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(holder) + 8);
            bump_hit();
            return 1;
        }

        const int32_t rc = orig(bag, key, out_val);
        if (rc != 0 && known_int_vt == nullptr && vt != nullptr) {
            void* expected = nullptr;
            int_holder_vtable_.compare_exchange_strong(expected, vt, std::memory_order_release, std::memory_order_relaxed);
        }
        if (track) stats.prop_bag_int_misses.fetch_add(1, std::memory_order_relaxed);
        return rc;
    }

private:
    using OffIntFn       = int32_t(__fastcall*)(void* offscreen);
    using OffTileAllocFn = int32_t(__fastcall*)(void* offscreen, int32_t x, int32_t y);
    using AccCtorFn      = void(__fastcall*)(void* acc, void* offscreen);
    using AccDtorFn      = void(__fastcall*)(void* acc);
    using AccLockFn      = int32_t(__fastcall*)(void* acc, int32_t write_mode, const int32_t* rect);
    using AccPtrFn       = uint8_t*(__fastcall*)(void* acc);
    using TileAccMoveFn  = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);
    using ClipLineFn     = int32_t(__fastcall*)(const double* pt0, const double* pt1, const int32_t* clip_rc, int32_t thickness, double out_pts[4]);

    OffIntFn       fn_get_w_         = nullptr;
    OffIntFn       fn_get_h_         = nullptr;
    OffIntFn       fn_get_tile_w_    = nullptr;
    OffIntFn       fn_get_tile_h_    = nullptr;
    OffIntFn       fn_get_fmt_       = nullptr;
    OffIntFn       fn_get_def_alpha_ = nullptr;
    OffTileAllocFn fn_is_tile_alloc_ = nullptr;
    AccCtorFn      fn_acc_ctor_      = nullptr;
    AccDtorFn      fn_acc_dtor_      = nullptr;
    AccLockFn      fn_acc_lock_      = nullptr;
    TileAccMoveFn  fn_move_to_       = nullptr;
    AccPtrFn       fn_acc_alpha_     = nullptr;
    AccPtrFn       fn_acc_rgb_       = nullptr;
    OffIntFn       fn_acc_astr_      = nullptr;
    OffIntFn       fn_acc_rstr_      = nullptr;
    OffIntFn       fn_acc_fmt_       = nullptr;
    OffIntFn       fn_acc_abpp_      = nullptr;
    OffIntFn       fn_acc_rbpp_      = nullptr;
    ClipLineFn     fn_clip_line_     = nullptr;

    mutable std::atomic<void*>    int_holder_vtable_{nullptr};
    mutable std::atomic<uint64_t> e41v2_sparse_hits_{0};
    mutable std::atomic<uint64_t> e41v2_fallbacks_{0};
    mutable std::atomic<uint64_t> e41v2_tiles_skipped_{0};
    mutable std::atomic<uint64_t> e41v2_tiles_blended_{0};
};

// ============================================================================
// ENGINE 48 (v3.5.8): Bit-Exact AVX2 FillTileSubRect (0x14341B6E0) &
// FillTileFull (0x14341BFB0)
//
// Replaces:
//   - Scalar byte-at-a-time alpha-only fill (reloading rect->x1 every pixel!)
//   - 65,536/tile per-pixel calls to 0x14341AC20 (each doing 3 scalar divides!)
//   - Cache-polluting rep stosd / per-row memset on 256x256 RGBX tiles
//
// 100% bit-exact with CLIPStudioPaint.exe @ 0x14341B6E0 / 0x14341BFB0 / 0x14341AC20:
//   - Exact `mulhi_epu16(x, 0x8081) >> 7` == `x / 255` across all x in [0, 65025]
//   - Preserves byte 3 (X) on blend paths and writes 0xFF byte 3 on overwrite paths
//   - Uses non-temporal `_mm256_stream_si256` + `_mm_sfence()` on contiguous >=256 KB fills!
// ============================================================================
namespace tile_fill_avx2 {

inline void fill_bytes_fast(uint8_t* dst, size_t n, uint8_t val) noexcept {
    if (n == 0) return;
    if (n < 64) {
        std::memset(dst, val, n);
        return;
    }
    const __m256i v = _mm256_set1_epi8(static_cast<char>(val));
    size_t i = 0;
    if (n >= (4u * 1024u * 1024u)) {
        // >= 4 MB contiguous fill: align to 32B then non-temporal stream to avoid polluting L3 cache!
        const uintptr_t mis = reinterpret_cast<uintptr_t>(dst) & 31u;
        if (mis != 0) {
            const size_t head = 32u - mis;
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
            i = head;
        }
        for (; i + 128 <= n; i += 128) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i),      v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 32), v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 64), v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 96), v);
        }
        for (; i + 32 <= n; i += 32) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i), v);
        }
        _mm_sfence();
    } else {
        for (; i + 128 <= n; i += 128) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),      v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 32), v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 64), v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 96), v);
        }
        for (; i + 32 <= n; i += 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), v);
        }
    }
    if (i < n) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + n - 32), v);
    }
}

inline void fill_u32_fast(uint32_t* dst, size_t count, uint32_t px32) noexcept {
    if (count == 0) return;
    const __m256i v = _mm256_set1_epi32(static_cast<int>(px32));
    size_t i = 0;
    if (count >= (1024u * 1024u)) {
        // >= 4 MB contiguous fill: align to 32B and non-temporal stream!
        while (i < count && ((reinterpret_cast<uintptr_t>(dst + i) & 31u) != 0u)) {
            dst[i++] = px32;
        }
        for (; i + 32 <= count; i += 32) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i),      v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 8),  v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 16), v);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 24), v);
        }
        for (; i + 8 <= count; i += 8) {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i), v);
        }
        _mm_sfence();
    } else {
        for (; i + 32 <= count; i += 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),      v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8),  v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 16), v);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 24), v);
        }
        for (; i + 8 <= count; i += 8) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), v);
        }
    }
    for (; i < count; ++i) {
        dst[i] = px32;
    }
}

// Bit-exact AVX2 replacement for 0x14341AC20 across a 2D rect:
//   - a == 0:   no-op
//   - a == 255: writes B, G, R preserving byte 3 (X), sets dst_a = 0xFF
//   - 1..254:   dst_c = (dst_c * (255 - a) + src_c * a) / 255 (preserving byte 3 X!), dst_a = 0xFF
inline void blend_solid_rgbx_rect_avx2(
    uint8_t* dst_rgb,
    int32_t  rgb_stride,
    uint8_t* dst_a,
    int32_t  a_stride,
    int32_t  w,
    int32_t  h,
    uint8_t  r,
    uint8_t  g,
    uint8_t  b,
    uint8_t  a
) noexcept {
    if (w <= 0 || h <= 0 || a == 0) return;

    if (a == 255u) {
        const uint32_t bgr = static_cast<uint32_t>(b)
                           | (static_cast<uint32_t>(g) << 8)
                           | (static_cast<uint32_t>(r) << 16);
        const __m256i v_bgr  = _mm256_set1_epi32(static_cast<int>(bgr));
        const __m256i mask_x = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        for (int32_t y = 0; y < h; ++y) {
            uint8_t* rp = dst_rgb + static_cast<ptrdiff_t>(y) * rgb_stride;
            int32_t x = 0;
            for (; x + 8 <= w; x += 8) {
                const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rp + x * 4));
                const __m256i o = _mm256_or_si256(v_bgr, _mm256_and_si256(d, mask_x));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + x * 4), o);
            }
            for (; x < w; ++x) {
                uint8_t* p = rp + x * 4;
                p[0] = b;
                p[1] = g;
                p[2] = r;
            }
            fill_bytes_fast(dst_a + static_cast<ptrdiff_t>(y) * a_stride, static_cast<size_t>(w), 0xFFu);
        }
        return;
    }

    const uint16_t inv_u16 = static_cast<uint16_t>(255u - a);
    const uint16_t sa_b    = static_cast<uint16_t>(static_cast<uint32_t>(b) * a);
    const uint16_t sa_g    = static_cast<uint16_t>(static_cast<uint32_t>(g) * a);
    const uint16_t sa_r    = static_cast<uint16_t>(static_cast<uint32_t>(r) * a);

    // 16-bit vectors: [B, G, R, X] repeated across 4 pixels per 256-bit register
    const __m256i v_inv   = _mm256_setr_epi16(
        inv_u16, inv_u16, inv_u16, 0, inv_u16, inv_u16, inv_u16, 0,
        inv_u16, inv_u16, inv_u16, 0, inv_u16, inv_u16, inv_u16, 0
    );
    const __m256i v_src   = _mm256_setr_epi16(
        sa_b, sa_g, sa_r, 0, sa_b, sa_g, sa_r, 0,
        sa_b, sa_g, sa_r, 0, sa_b, sa_g, sa_r, 0
    );
    const __m256i v_magic = _mm256_set1_epi16(static_cast<short>(0x8081u));
    const __m256i mask_bgr = _mm256_set1_epi32(0x00FFFFFF);
    const __m256i mask_x   = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

    for (int32_t y = 0; y < h; ++y) {
        uint8_t* rp = dst_rgb + static_cast<ptrdiff_t>(y) * rgb_stride;
        int32_t x = 0;
        for (; x + 8 <= w; x += 8) {
            const __m256i d   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rp + x * 4));
            const __m256i dlo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(d));
            const __m256i dhi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(d, 1));

            const __m256i sum_lo = _mm256_add_epi16(_mm256_mullo_epi16(dlo, v_inv), v_src);
            const __m256i sum_hi = _mm256_add_epi16(_mm256_mullo_epi16(dhi, v_inv), v_src);

            const __m256i out_lo = _mm256_srli_epi16(_mm256_mulhi_epu16(sum_lo, v_magic), 7);
            const __m256i out_hi = _mm256_srli_epi16(_mm256_mulhi_epu16(sum_hi, v_magic), 7);

            const __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(out_lo, out_hi), _MM_SHUFFLE(3, 1, 2, 0));
            const __m256i merged = _mm256_or_si256(_mm256_and_si256(packed, mask_bgr), _mm256_and_si256(d, mask_x));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(rp + x * 4), merged);
        }
        for (; x < w; ++x) {
            uint8_t* p = rp + x * 4;
            p[0] = static_cast<uint8_t>((static_cast<uint32_t>(p[0]) * inv_u16 + sa_b) / 255u);
            p[1] = static_cast<uint8_t>((static_cast<uint32_t>(p[1]) * inv_u16 + sa_g) / 255u);
            p[2] = static_cast<uint8_t>((static_cast<uint32_t>(p[2]) * inv_u16 + sa_r) / 255u);
        }
        fill_bytes_fast(dst_a + static_cast<ptrdiff_t>(y) * a_stride, static_cast<size_t>(w), 0xFFu);
    }
}

// Fast AVX2 replacement for FillTileSubRect (0x1434AD070 on 5.2.1.0); returns false to fall back to orig!
inline bool try_fill_tile_subrect_avx2(
    uint8_t*        tile,
    const int32_t*  rect,
    const uint32_t* color,
    const uint32_t* alpha,
    TurboStats*     stats,
    bool            track
) noexcept {
    if (!tile || !rect || !color) return false;
    uint8_t* tile_buf = *reinterpret_cast<uint8_t* const*>(tile + 0x18);
    if (!tile_buf) return true; // Exact stock early-out at 0x14341B6EE!

    const int32_t ch_bytes = *reinterpret_cast<const int32_t*>(tile + 0x4C);
    if (ch_bytes != 1) return false; // 16-bit / 32-bit float -> stock

    const uint32_t flags  = *reinterpret_cast<const uint32_t*>(tile + 0x48);
    const int32_t  tile_w = *reinterpret_cast<const int32_t*>(tile + 0x70);
    const int32_t  tile_h = *reinterpret_cast<const int32_t*>(tile + 0x74);
    const int32_t  x0 = rect[0], y0 = rect[1], x1 = rect[2], y1 = rect[3];
    const int32_t  w  = x1 - x0;
    const int32_t  h  = y1 - y0;

    const uint8_t a = alpha ? static_cast<uint8_t>((*alpha) >> 24) : 0xFFu;
    const uint8_t r = static_cast<uint8_t>(color[0] >> 24);
    const uint8_t g = static_cast<uint8_t>(color[1] >> 24);
    const uint8_t b = static_cast<uint8_t>(color[2] >> 24);

    auto bump_stat = [&]() noexcept {
        if (!track || !stats) return;
        thread_local uint32_t tl_fill_calls = 0;
        if ((++tl_fill_calls & 255u) == 0u) {
            stats->tile_fill_avx2_calls.fetch_add(256u, std::memory_order_relaxed);
        }
    };

    // Verified @ 0x1434AD129: [rsp+0xA8] == [orig_rsp+0x20] == 4th arg `alpha` (r9)!
    if (alpha != nullptr && (flags & 1u) != 0u) {
        if ((flags & 0x40u) != 0u) return true; // exact stock early-out at 0x14341B7AA
        if (tile_w <= 0 || tile_h <= 0 || (tile_w & (tile_w - 1)) != 0 || (tile_h & (tile_h - 1)) != 0) {
            return false;
        }
        const int32_t lx = x0 & (tile_w - 1);
        const int32_t ly = y0 & (tile_h - 1);
        if (w <= 0 || h <= 0) return true;
        if (lx + w > tile_w || ly + h > tile_h) return false;

        if ((flags & 0x71u) == 1u) {
            // Alpha-only tile: replaces 1-byte-at-a-time loop @ 0x14341B800!
            uint8_t* ap = tile_buf + static_cast<ptrdiff_t>(ly) * tile_w + lx;
            if (w == tile_w) {
                fill_bytes_fast(ap, static_cast<size_t>(w) * static_cast<size_t>(h), a);
            } else {
                for (int32_t y = 0; y < h; ++y) {
                    fill_bytes_fast(ap + static_cast<ptrdiff_t>(y) * tile_w, static_cast<size_t>(w), a);
                }
            }
            bump_stat();
            return true;
        }

        if ((flags & 0x10u) != 0u) return false; // Grayscale blend -> stock
        const int32_t rgb_off = *reinterpret_cast<const int32_t*>(tile + 0x58);
        const int32_t rgb_px  = *reinterpret_cast<const int32_t*>(tile + 0x5C);
        const int32_t rgb_str = *reinterpret_cast<const int32_t*>(tile + 0x60);
        const int32_t a_px    = *reinterpret_cast<const int32_t*>(tile + 0x64);
        const int32_t a_str   = *reinterpret_cast<const int32_t*>(tile + 0x68);
        if (rgb_px != 4 || a_px != 1) return false;

        uint8_t* ap = tile_buf + static_cast<ptrdiff_t>(ly) * a_str + lx;
        uint8_t* rp = tile_buf + rgb_off + static_cast<ptrdiff_t>(ly) * rgb_str + static_cast<ptrdiff_t>(lx) * 4;
        // Preserve exact cursor side effects [tile+0x20]/[tile+0x28] = last pixel visited!
        *reinterpret_cast<uint8_t**>(tile + 0x20) = ap + static_cast<ptrdiff_t>(h - 1) * a_str + (w - 1);
        *reinterpret_cast<uint8_t**>(tile + 0x28) = rp + static_cast<ptrdiff_t>(h - 1) * rgb_str + static_cast<ptrdiff_t>(w - 1) * 4;

        blend_solid_rgbx_rect_avx2(rp, rgb_str, ap, a_str, w, h, r, g, b, a);
        bump_stat();
        return true;
    }

    // Overwrite path (0x14341BABE): require standard 8-bit RGBX or RGBX+Alpha
    if ((flags & 0x10u) != 0u || (flags & 0x20u) == 0u) return false;
    const int32_t rgb_off = *reinterpret_cast<const int32_t*>(tile + 0x58);
    const int32_t rgb_px  = *reinterpret_cast<const int32_t*>(tile + 0x5C);
    const int32_t rgb_str = *reinterpret_cast<const int32_t*>(tile + 0x60);
    const int32_t a_px    = *reinterpret_cast<const int32_t*>(tile + 0x64);
    const int32_t a_str   = *reinterpret_cast<const int32_t*>(tile + 0x68);
    if (rgb_px != 4 || ((flags & 1u) != 0u && a_px != 1)) return false;

    const int32_t ox = *reinterpret_cast<const int32_t*>(tile + 0x38);
    const int32_t oy = *reinterpret_cast<const int32_t*>(tile + 0x3C);
    const int32_t lx = x0 - ox;
    const int32_t ly = y0 - oy;
    uint8_t* ap = tile_buf + static_cast<ptrdiff_t>(lx) * a_px + static_cast<ptrdiff_t>(ly) * a_str;
    uint8_t* rp = tile_buf + rgb_off + static_cast<ptrdiff_t>(lx) * rgb_px + static_cast<ptrdiff_t>(ly) * rgb_str;

    *reinterpret_cast<int32_t*>(tile + 0x08)  = x0;
    *reinterpret_cast<int32_t*>(tile + 0x0C)  = y0;
    *reinterpret_cast<uint8_t**>(tile + 0x20) = ap;
    *reinterpret_cast<uint8_t**>(tile + 0x28) = rp;

    if (w <= 0 || h <= 0) {
        bump_stat();
        return true;
    }

    if ((flags & 1u) != 0u) {
        if (w == tile_w && a_str == tile_w) {
            fill_bytes_fast(ap, static_cast<size_t>(w) * static_cast<size_t>(h), a);
        } else {
            for (int32_t y = 0; y < h; ++y) {
                fill_bytes_fast(ap + static_cast<ptrdiff_t>(y) * a_str, static_cast<size_t>(w), a);
            }
        }
    }

    const uint32_t px32 = 0xFF000000u
                        | (static_cast<uint32_t>(r) << 16)
                        | (static_cast<uint32_t>(g) << 8)
                        | static_cast<uint32_t>(b);
    if (w == tile_w && rgb_str == tile_w * 4) {
        fill_u32_fast(reinterpret_cast<uint32_t*>(rp), static_cast<size_t>(w) * static_cast<size_t>(h), px32);
    } else {
        for (int32_t y = 0; y < h; ++y) {
            fill_u32_fast(reinterpret_cast<uint32_t*>(rp + static_cast<ptrdiff_t>(y) * rgb_str), static_cast<size_t>(w), px32);
        }
    }
    bump_stat();
    return true;
}

// Fast AVX2 replacement for 0x14341BFB0 (FillTileFull); returns false to fall back to orig!
inline bool try_fill_tile_full_avx2(
    uint8_t*        tile,
    const uint32_t* color,
    const uint32_t* alpha,
    TurboStats*     stats,
    bool            track
) noexcept {
    if (!tile || !color) return false;
    uint8_t* tile_buf = *reinterpret_cast<uint8_t* const*>(tile + 0x18);
    if (!tile_buf) return true; // Exact stock early-out at 0x14341BFBC

    const int32_t ch_bytes = *reinterpret_cast<const int32_t*>(tile + 0x4C);
    if (ch_bytes != 1) return false;

    const uint32_t flags  = *reinterpret_cast<const uint32_t*>(tile + 0x48);
    const int32_t  tile_w = *reinterpret_cast<const int32_t*>(tile + 0x70);
    const int32_t  tile_h = *reinterpret_cast<const int32_t*>(tile + 0x74);
    if (tile_w <= 0 || tile_h <= 0) return true;

    const uint8_t a = alpha ? static_cast<uint8_t>((*alpha) >> 24) : 0xFFu;
    const uint8_t r = static_cast<uint8_t>(color[0] >> 24);
    const uint8_t g = static_cast<uint8_t>(color[1] >> 24);
    const uint8_t b = static_cast<uint8_t>(color[2] >> 24);

    auto bump_stat = [&]() noexcept {
        if (!track || !stats) return;
        thread_local uint32_t tl_fill_calls = 0;
        if ((++tl_fill_calls & 255u) == 0u) {
            stats->tile_fill_avx2_calls.fetch_add(256u, std::memory_order_relaxed);
        }
    };

    if (alpha != nullptr && (flags & 1u) != 0u) {
        if ((flags & 0x40u) != 0u) return true;
        if ((flags & 0x71u) == 1u) {
            fill_bytes_fast(tile_buf, static_cast<size_t>(tile_w) * static_cast<size_t>(tile_h), a);
            bump_stat();
            return true;
        }
        if ((flags & 0x10u) != 0u) return false;
        const int32_t rgb_off = *reinterpret_cast<const int32_t*>(tile + 0x58);
        const int32_t rgb_px  = *reinterpret_cast<const int32_t*>(tile + 0x5C);
        const int32_t rgb_str = *reinterpret_cast<const int32_t*>(tile + 0x60);
        const int32_t a_px    = *reinterpret_cast<const int32_t*>(tile + 0x64);
        const int32_t a_str   = *reinterpret_cast<const int32_t*>(tile + 0x68);
        if (rgb_px != 4 || a_px != 1) return false;

        uint8_t* ap = tile_buf;
        uint8_t* rp = tile_buf + rgb_off;
        *reinterpret_cast<uint8_t**>(tile + 0x20) = ap + static_cast<ptrdiff_t>(tile_h - 1) * a_str + (tile_w - 1);
        *reinterpret_cast<uint8_t**>(tile + 0x28) = rp + static_cast<ptrdiff_t>(tile_h - 1) * rgb_str + static_cast<ptrdiff_t>(tile_w - 1) * 4;

        blend_solid_rgbx_rect_avx2(rp, rgb_str, ap, a_str, tile_w, tile_h, r, g, b, a);
        bump_stat();
        return true;
    }

    // Overwrite path (0x14341C264): require standard 8-bit RGBX or RGBX+Alpha
    if ((flags & 0x10u) != 0u || (flags & 0x20u) == 0u) return false;
    const int32_t num_ch  = *reinterpret_cast<const int32_t*>(tile + 0x50);
    const int32_t rgb_off = *reinterpret_cast<const int32_t*>(tile + 0x6C);
    if (num_ch != 4) return false;

    const size_t total_px = static_cast<size_t>(tile_w) * static_cast<size_t>(tile_h);
    if ((flags & 1u) != 0u) {
        fill_bytes_fast(tile_buf, total_px, a);
    }
    const uint32_t px32 = 0xFF000000u
                        | (static_cast<uint32_t>(r) << 16)
                        | (static_cast<uint32_t>(g) << 8)
                        | static_cast<uint32_t>(b);
    fill_u32_fast(reinterpret_cast<uint32_t*>(tile_buf + rgb_off), total_px, px32);
    bump_stat();
    return true;
}

} // namespace tile_fill_avx2

} // namespace csp_turbo
