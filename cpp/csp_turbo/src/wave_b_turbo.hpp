#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"
#include "ui_turbo_engines.hpp"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// WAVE B (v3.7.3) EXPERIMENTAL ENGINES — ALL GATED IN EXPERIMENTAL TAB
//   Engine 63: Brush Engine AVX2 (PWBrushToolStroke::MergeAlpha15to8 @ 0x326A670)
//              + Windows Ink Device Cache (USER32!GetPointerDeviceRects/Properties IAT)
//   Engine 64: Mipmap Downsample AVX2 (PWOffscreenMipmap::Downsample_8bit @ 0x3471460)
//   Engine 65: Timeline UI Dirty-Strip Playhead Invalidation (0x323D630)
//   Engine 66: Color Management Exact IccDEV Parametric TRC LUT Cache (0x3B373B0)
// ============================================================================

// ----------------------------------------------------------------------------
// ENGINE 63a: Bit-Exact AVX2 PWBrushToolStroke::MergeAlpha15to8 (0x326A670)
// Stock inner loop (0x326A7C0..0x326A7DE):
//   for (x = 0; x < w; ++x) {
//       uint16_t v = src[x];
//       if (v != 0) {
//           uint8_t a8 = (uint8_t)(((int32_t)v - 1) >> 7);
//           if (a8 > dst[x]) dst[x] = a8;
//       }
//   }
// ----------------------------------------------------------------------------
inline void merge_alpha_15_to_8_row_avx2(
    const uint16_t* __restrict src,
    uint8_t* __restrict        dst,
    int32_t                    w
) noexcept {
    int32_t x = 0;
    const __m256i v_one  = _mm256_set1_epi16(1);
    const __m256i v_max15 = _mm256_set1_epi16(static_cast<short>(0x8000));

    for (; x + 16 <= w; x += 16) {
        const __m256i v16 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x));
        if (_mm256_testz_si256(v16, v16)) continue; // 16-px all-zero fast skip!

        // Check if any lane > 0x8000 (impossible for 15-bit 0..0x8000 stroke alpha; guard for 100% parity!)
        const __m256i over = _mm256_subs_epu16(v16, v_max15);
        if (_mm256_testz_si256(over, over)) {
            // For v in [0..0x8000]:
            //   v == 0      -> subs_epu16(0, 1) = 0 -> >>7 = 0 -> max_epu8(0, dst) == dst!
            //   1..0x8000   -> (v - 1) >> 7 in [0..255] -> exact match to stock!
            const __m256i sh    = _mm256_srli_epi16(_mm256_subs_epu16(v16, v_one), 7);
            const __m128i lo8   = _mm256_castsi256_si128(sh);
            const __m128i hi8   = _mm256_extracti128_si256(sh, 1);
            const __m128i a8    = _mm_packus_epi16(lo8, hi8);
            const __m128i cur   = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + x));
            const __m128i out   = _mm_max_epu8(a8, cur);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), out);
        } else {
            for (int32_t i = 0; i < 16; ++i) {
                const uint16_t v = src[x + i];
                if (v != 0u) {
                    const uint8_t a8 = static_cast<uint8_t>((static_cast<int32_t>(v) - 1) >> 7);
                    if (a8 > dst[x + i]) dst[x + i] = a8;
                }
            }
        }
    }

    for (; x < w; ++x) {
        const uint16_t v = src[x];
        if (v != 0u) {
            const uint8_t a8 = static_cast<uint8_t>((static_cast<int32_t>(v) - 1) >> 7);
            if (a8 > dst[x]) dst[x] = a8;
        }
    }
}

class BrushMergeAlphaTurbo {
public:
    using GetStrokeOffFn = BoostSharedPtr*(__fastcall*)(void* brush_draw, BoostSharedPtr* out_sp);
    using LockCtorFn     = void(__fastcall*)(void*, void*);
    using LockDtorFn     = void(__fastcall*)(void*);
    using LockRectFn     = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using LockSeekFn     = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using GetAlphaPtrFn  = uint8_t*(__fastcall*)(void*);
    using GetAlphaStrFn  = int32_t(__fastcall*)(void*);
    using IterCtorFn     = void(__fastcall*)(void*, void*, int32_t);
    using IterNextFn     = int32_t(__fastcall*)(void*, int32_t*);
    using SpDtorFn       = void(__fastcall*)(void*);

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_get_stroke_off_ = g_sym_table.helper_fn<GetStrokeOffFn>("PWBrushDraw::GetStrokeOffscreen");
        fn_lock_ctor_      = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_      = g_sym_table.helper_fn<LockDtorFn>("TileAcc::Dtor");
        fn_lock_rect_      = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_      = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_alpha_ptr_      = g_sym_table.helper_fn<GetAlphaPtrFn>("TileAcc::GetAlphaPtr");
        fn_alpha_str_      = g_sym_table.helper_fn<GetAlphaStrFn>("TileAcc::GetAlphaStride");
        fn_iter_ctor_      = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorAll");
        fn_iter_next_      = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_sp_dtor_        = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    }

    bool ready() const noexcept {
        return fn_get_stroke_off_ && fn_lock_ctor_ && fn_lock_dtor_ && fn_lock_rect_ &&
               fn_lock_seek_ && fn_alpha_ptr_ && fn_alpha_str_ && fn_iter_ctor_ &&
               fn_iter_next_ && fn_sp_dtor_;
    }

    bool try_run_seh(void* stroke, BoostSharedPtr* dst_off_sp, const int32_t* rect) noexcept {
        if (!ready() || !stroke || !dst_off_sp || !dst_off_sp->ptr || !rect) return false;
        __try {
            return run_impl(stroke, dst_off_sp, rect);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> pixels{0};

private:
    bool run_impl(void* stroke, BoostSharedPtr* dst_off_sp, const int32_t* rect) noexcept {
        void* brush_draw = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(stroke) + 0x08);
        if (!brush_draw) return false;

        BoostSharedPtr src_sp{ nullptr, nullptr };
        fn_get_stroke_off_(brush_draw, &src_sp);
        if (!src_sp.ptr) {
            if (src_sp.ctrl) fn_sp_dtor_(&src_sp);
            // Win64 ABI: dst_off_sp is a 16B boost::shared_ptr passed by value -> callee destroys it!
            fn_sp_dtor_(dst_off_sp);
            return true;
        }

        alignas(16) uint8_t src_acc[0x180]{};
        alignas(16) uint8_t dst_acc[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};

        fn_lock_ctor_(src_acc, src_sp.ptr);
        if (!fn_lock_rect_(src_acc, 0, rect)) {
            fn_lock_dtor_(src_acc);
            fn_sp_dtor_(&src_sp);
            return false;
        }
        const int64_t src_str_bytes = static_cast<int64_t>(fn_alpha_str_(src_acc) >> 1) * 2LL;

        fn_lock_ctor_(dst_acc, dst_off_sp->ptr);
        if (!fn_lock_rect_(dst_acc, 1, rect)) {
            fn_lock_dtor_(dst_acc);
            fn_lock_dtor_(src_acc);
            fn_sp_dtor_(&src_sp);
            return false;
        }
        const int64_t dst_str_bytes = static_cast<int64_t>(fn_alpha_str_(dst_acc));

        fn_iter_ctor_(iter_buf, src_acc, 1);
        int32_t sub[4]{};
        uint64_t total_px = 0;
        while (fn_iter_next_(iter_buf, sub)) {
            const int32_t w = sub[2] - sub[0];
            const int32_t h = sub[3] - sub[1];
            if (w <= 0 || h <= 0) continue;

            if (!fn_lock_seek_(src_acc, sub[0], sub[1]) || !fn_lock_seek_(dst_acc, sub[0], sub[1])) {
                // R6: Unwind locks and fall back to stock merge (max-blend is idempotent for any prior subrects).
                fn_lock_dtor_(dst_acc);
                fn_lock_dtor_(src_acc);
                fn_sp_dtor_(&src_sp);
                return false;
            }
            const uint8_t* sp = fn_alpha_ptr_(src_acc);
            uint8_t* dp = fn_alpha_ptr_(dst_acc);
            if (!sp || !dp) {
                fn_lock_dtor_(dst_acc);
                fn_lock_dtor_(src_acc);
                fn_sp_dtor_(&src_sp);
                return false;
            }

            for (int32_t y = 0; y < h; ++y) {
                merge_alpha_15_to_8_row_avx2(
                    reinterpret_cast<const uint16_t*>(sp), dp, w
                );
                sp += src_str_bytes;
                dp += dst_str_bytes;
            }
            total_px += static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        }

        fn_lock_dtor_(dst_acc);
        fn_lock_dtor_(src_acc);
        fn_sp_dtor_(&src_sp);
        // Win64 ABI: dst_off_sp is a 16B boost::shared_ptr passed by value -> callee destroys it!
        fn_sp_dtor_(dst_off_sp);

        calls.fetch_add(1, std::memory_order_relaxed);
        pixels.fetch_add(total_px, std::memory_order_relaxed);
        return true;
    }

    GetStrokeOffFn fn_get_stroke_off_ = nullptr;
    LockCtorFn     fn_lock_ctor_      = nullptr;
    LockDtorFn     fn_lock_dtor_      = nullptr;
    LockRectFn     fn_lock_rect_      = nullptr;
    LockSeekFn     fn_lock_seek_      = nullptr;
    GetAlphaPtrFn  fn_alpha_ptr_      = nullptr;
    GetAlphaStrFn  fn_alpha_str_      = nullptr;
    IterCtorFn     fn_iter_ctor_      = nullptr;
    IterNextFn     fn_iter_next_      = nullptr;
    SpDtorFn       fn_sp_dtor_        = nullptr;
};

// ----------------------------------------------------------------------------
// ENGINE 63b: Windows Ink Pointer Device Rects & Properties Cache
// Eliminates 1-3 win32u kernel round-trips on EVERY pen packet & pen-down!
// ----------------------------------------------------------------------------
class WindowsInkDeviceCache {
public:
    using GetPtrRectsFn = BOOL(WINAPI*)(HANDLE device, RECT* pointerDeviceRect, RECT* displayRect);
    using GetPtrPropsFn = BOOL(WINAPI*)(HANDLE device, UINT32* propertyCount, POINTER_DEVICE_PROPERTY* pointerProperties);

    void bump_display_epoch() noexcept {
        display_epoch_.fetch_add(1, std::memory_order_release);
    }

    BOOL get_device_rects(
        GetPtrRectsFn orig_fn,
        HANDLE        device,
        RECT*         pointer_rect,
        RECT*         display_rect,
        bool          enabled
    ) noexcept {
        if (!orig_fn) return FALSE;
        if (!enabled || !device || !pointer_rect || !display_rect) {
            return orig_fn(device, pointer_rect, display_rect);
        }
        const uint64_t now_ms = GetTickCount64();
        const uint64_t ep     = display_epoch_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& e : rect_entries_) {
                if (e.valid && e.device == device && e.epoch == ep && (now_ms - e.stamp_ms) < 5000ULL) {
                    *pointer_rect = e.ptr_rc;
                    *display_rect = e.disp_rc;
                    rect_hits.fetch_add(1, std::memory_order_relaxed);
                    return TRUE;
                }
            }
        }
        const BOOL ok = orig_fn(device, pointer_rect, display_rect);
        if (ok) {
            std::lock_guard<std::mutex> lk(mtx_);
            RectEntry* dst = nullptr;
            for (auto& e : rect_entries_) {
                if (e.valid && e.device == device) { dst = &e; break; }
            }
            if (!dst) {
                dst = &rect_entries_[rect_next_ & 7u];
                ++rect_next_;
            }
            dst->device   = device;
            dst->epoch    = ep;
            dst->stamp_ms = now_ms;
            dst->ptr_rc   = *pointer_rect;
            dst->disp_rc  = *display_rect;
            dst->valid    = true;
            rect_misses.fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    }

    BOOL get_device_properties(
        GetPtrPropsFn            orig_fn,
        HANDLE                   device,
        UINT32*                  prop_count,
        POINTER_DEVICE_PROPERTY* props,
        bool                     enabled
    ) noexcept {
        if (!orig_fn) return FALSE;
        if (!enabled || !device || !prop_count) {
            return orig_fn(device, prop_count, props);
        }
        const uint64_t now_ms = GetTickCount64();
        const uint64_t ep     = display_epoch_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& e : prop_entries_) {
                if (e.valid && e.device == device && e.epoch == ep && (now_ms - e.stamp_ms) < 5000ULL) {
                    if (props == nullptr) {
                        *prop_count = e.count;
                        prop_hits.fetch_add(1, std::memory_order_relaxed);
                        return TRUE;
                    }
                    if (*prop_count >= e.count) {
                        if (e.count > 0) {
                            std::memcpy(props, e.props.data(), static_cast<size_t>(e.count) * sizeof(POINTER_DEVICE_PROPERTY));
                        }
                        *prop_count = e.count;
                        prop_hits.fetch_add(1, std::memory_order_relaxed);
                        return TRUE;
                    }
                    // Caller buffer smaller than cached count -> let OS set exact error code
                    break;
                }
            }
        }

        const BOOL ok = orig_fn(device, prop_count, props);
        if (ok && props != nullptr && *prop_count > 0 && *prop_count <= 256u) {
            std::lock_guard<std::mutex> lk(mtx_);
            PropEntry* dst = nullptr;
            for (auto& e : prop_entries_) {
                if (e.valid && e.device == device) { dst = &e; break; }
            }
            if (!dst) {
                dst = &prop_entries_[prop_next_ & 7u];
                ++prop_next_;
            }
            dst->device   = device;
            dst->epoch    = ep;
            dst->stamp_ms = now_ms;
            dst->count    = *prop_count;
            dst->props.assign(props, props + *prop_count);
            dst->valid    = true;
            prop_misses.fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    }

    std::atomic<uint64_t> rect_hits{0};
    std::atomic<uint64_t> rect_misses{0};
    std::atomic<uint64_t> prop_hits{0};
    std::atomic<uint64_t> prop_misses{0};

private:
    struct RectEntry {
        HANDLE   device   = nullptr;
        uint64_t epoch    = 0;
        uint64_t stamp_ms = 0;
        RECT     ptr_rc{};
        RECT     disp_rc{};
        bool     valid    = false;
    };
    struct PropEntry {
        HANDLE                               device   = nullptr;
        uint64_t                             epoch    = 0;
        uint64_t                             stamp_ms = 0;
        UINT32                               count    = 0;
        std::vector<POINTER_DEVICE_PROPERTY> props;
        bool                                 valid    = false;
    };

    std::atomic<uint64_t> display_epoch_{1};
    std::mutex            mtx_;
    RectEntry             rect_entries_[8]{};
    PropEntry             prop_entries_[8]{};
    uint32_t              rect_next_ = 0;
    uint32_t              prop_next_ = 0;
};

// ----------------------------------------------------------------------------
// ENGINE 64: Bit-Exact AVX2 PWOffscreenMipmap::Downsample_8bit (0x3471460)
// Eliminates 3 hardware integer DIVs per pixel in 2x2 mipmap downsampling!
// Exact 64-bit reciprocal table for sumA in [1..1020] -> PROVEN 0 bit diffs!
// ----------------------------------------------------------------------------
struct MipmapRecipTable1020 {
    alignas(64) uint64_t magic[1021]{};

    MipmapRecipTable1020() noexcept {
        magic[0] = 0ULL;
        for (uint32_t s = 1u; s <= 1020u; ++s) {
            magic[s] = ((1ULL << 32) + static_cast<uint64_t>(s) - 1ULL) / static_cast<uint64_t>(s);
        }
    }
};

inline const MipmapRecipTable1020& get_mipmap_recip_table() noexcept {
    static const MipmapRecipTable1020 tbl;
    return tbl;
}

// Bit-exact 2x2 premultiplied downsample of one output scanline (dst_w pixels).
// Matches 0x143471460 (shift == 1) byte-for-byte including:
//   - sumA == 0 -> dst_a = 0, dst_rgb[0..2] = 0xFF (white), byte 3 preserved
//   - sumA >  0 -> dst_a = sumA >> 2, dst_rgb[c] = sumC / sumA, byte 3 preserved
inline void mipmap_downsample_8bit_2x2_row_avx2(
    const uint8_t* __restrict s_rgb0,
    const uint8_t* __restrict s_rgb1,
    const uint8_t* __restrict s_a0,
    const uint8_t* __restrict s_a1,
    uint8_t* __restrict       d_rgb,
    uint8_t* __restrict       d_a,
    int32_t                   dst_w
) noexcept {
    const uint64_t* recip = get_mipmap_recip_table().magic;
    int32_t ox = 0;

    const __m128i v_ff16       = _mm_set1_epi8(static_cast<char>(0xFF));
    const __m256i v_zero       = _mm256_setzero_si256();
    const __m256i v_white_bgr0 = _mm256_set1_epi32(0x00FFFFFF);
    const __m256i v_mask_b3    = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    const __m256i v_mask_rgb   = _mm256_set1_epi32(0x00FFFFFF);

    for (; ox + 8 <= dst_w; ox += 8) {
        const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_a0 + ox * 2));
        const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_a1 + ox * 2));

        // Fast Path A: All 32 source alpha bytes == 0 -> 8 transparent white pixels in 4 cycles!
        const __m128i a_or = _mm_or_si128(a0, a1);
        if (_mm_testz_si128(a_or, a_or)) {
            const uint64_t z64 = 0ULL;
            std::memcpy(d_a + ox, &z64, 8);
            const __m256i dcur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d_rgb + ox * 4));
            const __m256i out  = _mm256_or_si256(v_white_bgr0, _mm256_and_si256(dcur, v_mask_b3));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_rgb + ox * 4), out);
            continue;
        }

        // Fast Path B: All 32 source alpha bytes == 0xFF -> exact (c00+c10+c01+c11)>>2 with ZERO divs!
        const __m128i a_and = _mm_and_si128(a0, a1);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(a_and, v_ff16)) == 0xFFFF) {
            const uint64_t ff64 = 0xFFFFFFFFFFFFFFFFULL;
            std::memcpy(d_a + ox, &ff64, 8);

            // Process 2 groups of 4 output pixels (8 source pixels per row per group = 32B)
            const uint8_t* p0 = s_rgb0 + ox * 8;
            const uint8_t* p1 = s_rgb1 + ox * 8;
            uint8_t*       dp = d_rgb  + ox * 4;

            for (int grp = 0; grp < 2; ++grp) {
                // Load 8 source BGRX pixels from row 0 and row 1
                const __m256i r0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + grp * 32));
                const __m256i r1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + grp * 32));
                // Deinterleave even/odd pixels within each 128-bit lane:
                //   lane 0 has px 0,1,2,3 -> evens=(0,2), odds=(1,3)
                //   lane 1 has px 4,5,6,7 -> evens=(4,6), odds=(5,7)
                const __m256i r0_ev = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(r0), _mm256_castsi256_ps(r0), 0x88));
                const __m256i r0_od = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(r0), _mm256_castsi256_ps(r0), 0xDD));
                const __m256i r1_ev = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(r1), _mm256_castsi256_ps(r1), 0x88));
                const __m256i r1_od = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(r1), _mm256_castsi256_ps(r1), 0xDD));

                // Unpack low 2 pixels of each 128-bit lane -> 16-bit channels (4 pixels total across 2 lanes!)
                const __m256i s0 = _mm256_add_epi16(_mm256_unpacklo_epi8(r0_ev, v_zero), _mm256_unpacklo_epi8(r0_od, v_zero));
                const __m256i s1 = _mm256_add_epi16(_mm256_unpacklo_epi8(r1_ev, v_zero), _mm256_unpacklo_epi8(r1_od, v_zero));
                const __m256i avg16 = _mm256_srli_epi16(_mm256_add_epi16(s0, s1), 2);
                const __m128i lo_px = _mm256_castsi256_si128(avg16);      // out px 0, 1 (16-bit)
                const __m128i hi_px = _mm256_extracti128_si256(avg16, 1); // out px 2, 3 (16-bit)
                const __m128i packed = _mm_packus_epi16(lo_px, hi_px);    // 4 packed BGRX pixels!

                const __m128i dcur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dp + grp * 16));
                const __m128i out  = _mm_or_si128(
                    _mm_and_si128(packed, _mm256_castsi256_si128(v_mask_rgb)),
                    _mm_and_si128(dcur,   _mm256_castsi256_si128(v_mask_b3))
                );
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + grp * 16), out);
            }
            continue;
        }

        // Fast Path C: Mixed alpha -> exact 64-bit reciprocal table (ZERO hardware DIVs!)
        for (int32_t k = 0; k < 8; ++k) {
            const int32_t ix = ox + k;
            const int32_t sx = ix * 2;
            const uint32_t a00 = s_a0[sx],     a10 = s_a0[sx + 1];
            const uint32_t a01 = s_a1[sx],     a11 = s_a1[sx + 1];
            const uint32_t sumA = a00 + a10 + a01 + a11;
            uint8_t* dp = d_rgb + ix * 4;
            if (sumA == 0u) {
                d_a[ix] = 0u;
                dp[0] = 0xFFu; dp[1] = 0xFFu; dp[2] = 0xFFu;
            } else {
                d_a[ix] = static_cast<uint8_t>(sumA >> 2);
                const uint8_t* p00 = s_rgb0 + sx * 4;
                const uint8_t* p10 = p00 + 4;
                const uint8_t* p01 = s_rgb1 + sx * 4;
                const uint8_t* p11 = p01 + 4;
                const uint32_t sumB = p00[0] * a00 + p10[0] * a10 + p01[0] * a01 + p11[0] * a11;
                const uint32_t sumG = p00[1] * a00 + p10[1] * a10 + p01[1] * a01 + p11[1] * a11;
                const uint32_t sumR = p00[2] * a00 + p10[2] * a10 + p01[2] * a01 + p11[2] * a11;
                const uint64_t m    = recip[sumA];
                dp[0] = static_cast<uint8_t>((static_cast<uint64_t>(sumB) * m) >> 32);
                dp[1] = static_cast<uint8_t>((static_cast<uint64_t>(sumG) * m) >> 32);
                dp[2] = static_cast<uint8_t>((static_cast<uint64_t>(sumR) * m) >> 32);
            }
        }
    }

    // Scalar tail (< 8 output pixels) with zero-div reciprocal table
    for (; ox < dst_w; ++ox) {
        const int32_t sx = ox * 2;
        const uint32_t a00 = s_a0[sx],     a10 = s_a0[sx + 1];
        const uint32_t a01 = s_a1[sx],     a11 = s_a1[sx + 1];
        const uint32_t sumA = a00 + a10 + a01 + a11;
        uint8_t* dp = d_rgb + ox * 4;
        if (sumA == 0u) {
            d_a[ox] = 0u;
            dp[0] = 0xFFu; dp[1] = 0xFFu; dp[2] = 0xFFu;
        } else {
            d_a[ox] = static_cast<uint8_t>(sumA >> 2);
            const uint8_t* p00 = s_rgb0 + sx * 4;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = s_rgb1 + sx * 4;
            const uint8_t* p11 = p01 + 4;
            const uint32_t sumB = p00[0] * a00 + p10[0] * a10 + p01[0] * a01 + p11[0] * a11;
            const uint32_t sumG = p00[1] * a00 + p10[1] * a10 + p01[1] * a01 + p11[1] * a11;
            const uint32_t sumR = p00[2] * a00 + p10[2] * a10 + p01[2] * a01 + p11[2] * a11;
            const uint64_t m    = recip[sumA];
            dp[0] = static_cast<uint8_t>((static_cast<uint64_t>(sumB) * m) >> 32);
            dp[1] = static_cast<uint8_t>((static_cast<uint64_t>(sumG) * m) >> 32);
            dp[2] = static_cast<uint8_t>((static_cast<uint64_t>(sumR) * m) >> 32);
        }
    }
}

class MipmapDownsampleTurbo {
public:
    using GetPtrFn = uint8_t*(__fastcall*)(void*);
    using GetIntFn = int32_t(__fastcall*)(void*);

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_alpha_ptr_ = g_sym_table.helper_fn<GetPtrFn>("TileAcc::GetAlphaPtr");
        fn_rgb_ptr_   = g_sym_table.helper_fn<GetPtrFn>("TileAcc::GetRgbPtr");
        fn_alpha_str_ = g_sym_table.helper_fn<GetIntFn>("TileAcc::GetAlphaStride");
        fn_rgb_str_   = g_sym_table.helper_fn<GetIntFn>("TileAcc::GetRgbStride");
        fn_alpha_bpp_ = g_sym_table.helper_fn<GetIntFn>("TileAcc::GetAlphaBpp");
        fn_rgb_bpp_   = g_sym_table.helper_fn<GetIntFn>("TileAcc::GetRgbBpp");
        (void)get_mipmap_recip_table();
    }

    bool ready() const noexcept {
        return fn_alpha_ptr_ && fn_rgb_ptr_ && fn_alpha_str_ && fn_rgb_str_ && fn_alpha_bpp_ && fn_rgb_bpp_;
    }

    bool try_run_seh(void* dst_acc, void* src_acc, int32_t dst_w, int32_t dst_h, int32_t shift) noexcept {
        if (!ready() || !dst_acc || !src_acc || dst_w <= 0 || dst_h <= 0 || shift != 1) return false;
        __try {
            return run_impl(dst_acc, src_acc, dst_w, dst_h);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> out_pixels{0};

private:
    bool run_impl(void* dst_acc, void* src_acc, int32_t dst_w, int32_t dst_h) noexcept {
        const int32_t src_abpp = fn_alpha_bpp_(src_acc);
        const int32_t src_rbpp = fn_rgb_bpp_(src_acc);
        const int32_t dst_abpp = fn_alpha_bpp_(dst_acc);
        const int32_t dst_rbpp = fn_rgb_bpp_(dst_acc);
        if (src_abpp != 1 || src_rbpp != 4 || dst_abpp != 1 || dst_rbpp != 4) return false;

        const uint8_t* src_a   = fn_alpha_ptr_(src_acc);
        const uint8_t* src_rgb = fn_rgb_ptr_(src_acc);
        uint8_t*       dst_a   = fn_alpha_ptr_(dst_acc);
        uint8_t*       dst_rgb = fn_rgb_ptr_(dst_acc);
        if (!src_a || !src_rgb || !dst_a || !dst_rgb) return false;

        const int64_t src_astr = fn_alpha_str_(src_acc);
        const int64_t src_rstr = fn_rgb_str_(src_acc);
        const int64_t dst_astr = fn_alpha_str_(dst_acc);
        const int64_t dst_rstr = fn_rgb_str_(dst_acc);

        for (int32_t oy = 0; oy < dst_h; ++oy) {
            const int64_t sy = static_cast<int64_t>(oy) * 2LL;
            const uint8_t* sr0 = src_rgb + sy * src_rstr;
            const uint8_t* sr1 = sr0 + src_rstr;
            const uint8_t* sa0 = src_a   + sy * src_astr;
            const uint8_t* sa1 = sa0 + src_astr;
            uint8_t*       dr  = dst_rgb + static_cast<int64_t>(oy) * dst_rstr;
            uint8_t*       da  = dst_a   + static_cast<int64_t>(oy) * dst_astr;

            mipmap_downsample_8bit_2x2_row_avx2(sr0, sr1, sa0, sa1, dr, da, dst_w);
        }

        calls.fetch_add(1, std::memory_order_relaxed);
        out_pixels.fetch_add(static_cast<uint64_t>(dst_w) * static_cast<uint64_t>(dst_h), std::memory_order_relaxed);
        return true;
    }

    GetPtrFn fn_alpha_ptr_ = nullptr;
    GetPtrFn fn_rgb_ptr_   = nullptr;
    GetIntFn fn_alpha_str_ = nullptr;
    GetIntFn fn_rgb_str_   = nullptr;
    GetIntFn fn_alpha_bpp_ = nullptr;
    GetIntFn fn_rgb_bpp_   = nullptr;
};

// ----------------------------------------------------------------------------
// ENGINE 65: Timeline UI Dirty-Strip Playhead Invalidation (0x323D630)
// Replaces full-ruler ~1 MPix PWView::Invalidate with a ~60px vertical strip
// covering [min(old_x, new_x) - 28 .. max(old_x, new_x) + 28] during playback/scrub!
// Falls back to full stock invalidation on any scroll, zoom, resize, or update_flag!=0.
// ----------------------------------------------------------------------------
class TimelineUiTurbo {
public:
    using PWViewGetRootFn  = BoostSharedPtr*(__fastcall*)(void* view, BoostSharedPtr* out_sp);
    using PWViewLocRectFn  = void(__fastcall*)(void* view, int32_t out_rc[4]);
    using PWViewConvWinFn  = void(__fastcall*)(void* view, int32_t out_win_rc[4], const int32_t local_rc[4]);
    using RootInvRectFn    = void(__fastcall*)(void* root_view, const int32_t win_rc[4]);
    using SpDtorFn         = void(__fastcall*)(void*);

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_get_root_ = g_sym_table.helper_fn<PWViewGetRootFn>("PWView::GetRootView");
        fn_loc_rect_ = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
        fn_conv_win_ = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
        fn_sp_dtor_  = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
        vtbl_ruler_  = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeControllBarView"));
        reset_tracking();
    }

    void reset_tracking() noexcept {
        last_ruler_ = nullptr;
        last_fw_    = 0.0;
        last_sx_    = 0;
        last_px_    = -1;
        last_w_     = 0;
        last_h_     = 0;
        has_prev_   = false;
    }

    // Pure geometry helper (also unit-tested directly!)
    static bool compute_dirty_strip(
        int32_t prev_x,
        int32_t cur_x,
        const int32_t local_rc[4],
        int32_t pad_px,
        int32_t out_strip[4]
    ) noexcept {
        const int32_t vw = local_rc[2] - local_rc[0];
        const int32_t vh = local_rc[3] - local_rc[1];
        if (vw <= 128 || vh <= 8) return false;

        int32_t x0 = std::min(prev_x, cur_x) - pad_px;
        int32_t x1 = std::max(prev_x, cur_x) + pad_px;
        if (x0 < local_rc[0]) x0 = local_rc[0];
        if (x1 > local_rc[2]) x1 = local_rc[2];
        if (x1 <= x0) return false;
        // If dirty strip covers > 65% of the ruler width, just let stock do full invalidate
        if ((x1 - x0) * 100 > vw * 65) return false;

        out_strip[0] = x0;
        out_strip[1] = local_rc[1];
        out_strip[2] = x1;
        out_strip[3] = local_rc[3];
        return true;
    }

    // Returns true if dirty-strip invalidation handled the call; false -> fall back to stock!
    bool try_invalidate_playhead_strip_seh(
        void*   panel,
        int32_t update_flag,
        double  cur_frame,
        bool    loop_overlay_active
    ) noexcept {
        if (!fn_get_root_ || !fn_loc_rect_ || !fn_conv_win_ || !fn_sp_dtor_) return false;
        if (!panel || update_flag != 0 || loop_overlay_active || cur_frame < 0.0) {
            reset_tracking();
            return false;
        }
        __try {
            return try_invalidate_impl(panel, cur_frame);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            reset_tracking();
            return false;
        }
    }

    std::atomic<uint64_t> strip_hits{0};
    std::atomic<uint64_t> full_fallbacks{0};

private:
    bool try_invalidate_impl(void* panel, double cur_frame) noexcept {
        auto* ruler = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(panel) + 0x260);
        if (!ruler) { reset_tracking(); return false; }
        if (vtbl_ruler_ != 0 && *reinterpret_cast<const uint64_t*>(ruler) != vtbl_ruler_) {
            reset_tracking();
            return false;
        }

        const double  fw = *reinterpret_cast<const double*>(ruler + g_csp_structs.tl_ruler_frame_width);
        const int32_t sx = *reinterpret_cast<const int32_t*>(ruler + g_csp_structs.tl_ruler_scroll_x);
        if (fw <= 0.1 || fw > 1000.0) { reset_tracking(); return false; }

        int32_t loc_rc[4]{};
        fn_loc_rect_(ruler, loc_rc);
        const int32_t vw = loc_rc[2] - loc_rc[0];
        const int32_t vh = loc_rc[3] - loc_rc[1];
        if (vw <= 128 || vh <= 8) { reset_tracking(); return false; }

        const int32_t cur_px = loc_rc[0] + static_cast<int32_t>(cur_frame * fw + 1e-8) - sx;

        const bool same_view = has_prev_ && (ruler == last_ruler_) &&
                               (fw == last_fw_) && (sx == last_sx_) &&
                               (vw == last_w_) && (vh == last_h_);
        const int32_t prev_px = last_px_;

        // Update tracked state
        last_ruler_ = ruler;
        last_fw_    = fw;
        last_sx_    = sx;
        last_px_    = cur_px;
        last_w_     = vw;
        last_h_     = vh;
        has_prev_   = true;

        if (!same_view) {
            full_fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Pad generously (+/- 28px + half frame width) to cover red playhead handle & highlight cell cleanly!
        const int32_t pad = 28 + static_cast<int32_t>(fw * 0.6);
        int32_t strip_rc[4]{};
        if (!compute_dirty_strip(prev_px, cur_px, loc_rc, pad, strip_rc)) {
            full_fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        BoostSharedPtr root_sp{ nullptr, nullptr };
        fn_get_root_(ruler, &root_sp);
        if (!root_sp.ptr) {
            if (root_sp.ctrl) fn_sp_dtor_(&root_sp);
            full_fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        int32_t win_rc[4]{};
        fn_conv_win_(ruler, win_rc, strip_rc);
        auto** vtbl = *reinterpret_cast<void***>(root_sp.ptr);
        if (vtbl && vtbl[0x2A8u / 8u]) {
            auto fn_inv = reinterpret_cast<RootInvRectFn>(vtbl[0x2A8u / 8u]);
            fn_inv(root_sp.ptr, win_rc);
            fn_sp_dtor_(&root_sp);
            strip_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        fn_sp_dtor_(&root_sp);
        full_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    PWViewGetRootFn fn_get_root_ = nullptr;
    PWViewLocRectFn fn_loc_rect_ = nullptr;
    PWViewConvWinFn fn_conv_win_ = nullptr;
    SpDtorFn        fn_sp_dtor_  = nullptr;
    uint64_t        vtbl_ruler_  = 0;

    void*   last_ruler_ = nullptr;
    double  last_fw_    = 0.0;
    int32_t last_sx_    = 0;
    int32_t last_px_    = -1;
    int32_t last_w_     = 0;
    int32_t last_h_     = 0;
    bool    has_prev_   = false;
};

// ----------------------------------------------------------------------------
// ENGINE 66: Bit-Exact Per-Curve IccDEV Parametric TRC LUT Cache (0x3B373B0)
// Eliminates per-pixel powf()/log10f() in ICC color management for ALL 8-bit
// (i/255.0f) and 16-bit (i/65535.0f) quantized color inputs with 0.0 ULP error!
// ----------------------------------------------------------------------------
class IccTrcCacheTurbo {
public:
    using CurveApplyFn = float(__fastcall*)(void* curve, float x);

    float apply_cached(CurveApplyFn orig_fn, void* curve, float x, bool enabled) noexcept {
        if (!enabled || !curve || !orig_fn) return orig_fn(curve, x);
        if (!(x >= 0.0f && x <= 1.0f)) return orig_fn(curve, x);

        // Identify exact 8-bit (i/255.0f) or 16-bit (i/65535.0f) quantized inputs
        const int idx8 = static_cast<int>(x * 255.0f + 0.5f);
        const bool is_u8 = (static_cast<uint32_t>(idx8) <= 255u) &&
                           (x == static_cast<float>(idx8) * (1.0f / 255.0f));
        int idx16 = -1;
        if (!is_u8) {
            const int q16 = static_cast<int>(x * 65535.0f + 0.5f);
            if (static_cast<uint32_t>(q16) <= 65535u &&
                x == static_cast<float>(q16) * (1.0f / 65535.0f)) {
                idx16 = q16;
            } else {
                return orig_fn(curve, x);
            }
        }

        uint64_t sig = 0;
        if (!read_curve_sig_seh(curve, sig)) return orig_fn(curve, x);

        // Thread-local 4-slot curve cache (ZERO lock contention on parallel color transforms!)
        struct TlsCurveSlot {
            void*    curve    = nullptr;
            uint64_t sig      = 0;
            uint8_t  valid8[256]{};
            float    lut8[256]{};
            uint16_t tag16[1024]{};
            uint8_t  valid16[1024]{};
            float    lut16[1024]{};
        };
        struct TlsCache {
            TlsCurveSlot slots[4]{};
            uint32_t     next_evict = 0;
        };
        static thread_local std::unique_ptr<TlsCache> tl_ptr;
        if (!tl_ptr) {
            tl_ptr.reset(new (std::nothrow) TlsCache());
            if (!tl_ptr) return orig_fn(curve, x);
        }
        TlsCache& tl = *tl_ptr;

        TlsCurveSlot* slot = nullptr;
        for (int i = 0; i < 4; ++i) {
            if (tl.slots[i].curve == curve && tl.slots[i].sig == sig) {
                slot = &tl.slots[i];
                break;
            }
        }
        if (!slot) {
            slot = &tl.slots[tl.next_evict & 3u];
            ++tl.next_evict;
            slot->curve = curve;
            slot->sig   = sig;
            std::memset(slot->valid8,  0, sizeof(slot->valid8));
            std::memset(slot->valid16, 0, sizeof(slot->valid16));
        }

        if (is_u8) {
            if (slot->valid8[idx8]) {
                static thread_local uint32_t tl_hits8 = 0;
                if (++tl_hits8 == 64u) {
                    hits.fetch_add(64u, std::memory_order_relaxed);
                    tl_hits8 = 0;
                }
                return slot->lut8[idx8];
            }
            const float y = orig_fn(curve, x);
            slot->lut8[idx8]   = y;
            slot->valid8[idx8] = 1u;
            misses.fetch_add(1, std::memory_order_relaxed);
            return y;
        } else {
            const uint32_t b = static_cast<uint32_t>(idx16) & 1023u;
            if (slot->valid16[b] && slot->tag16[b] == static_cast<uint16_t>(idx16)) {
                static thread_local uint32_t tl_hits16 = 0;
                if (++tl_hits16 == 64u) {
                    hits.fetch_add(64u, std::memory_order_relaxed);
                    tl_hits16 = 0;
                }
                return slot->lut16[b];
            }
            const float y = orig_fn(curve, x);
            slot->tag16[b]   = static_cast<uint16_t>(idx16);
            slot->lut16[b]   = y;
            slot->valid16[b] = 1u;
            misses.fetch_add(1, std::memory_order_relaxed);
            return y;
        }
    }

    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> misses{0};

private:
    static bool read_curve_sig_seh(void* curve, uint64_t& out_sig) noexcept {
        __try {
            const auto* b = reinterpret_cast<const uint8_t*>(curve);
            const uint16_t type   = *reinterpret_cast<const uint16_t*>(b + 0x1C);
            const uint16_t sub    = *reinterpret_cast<const uint16_t*>(b + 0x1E);
            const auto*    params = *reinterpret_cast<const uint32_t* const*>(b + 0x20);
            if (type > 7u || !params) return false;
            const uint32_t p0 = params[0];
            uint64_t h = 0xCBF29CE484222325ULL;
            h = (h ^ type) * 0x100000001B3ULL;
            h = (h ^ sub)  * 0x100000001B3ULL;
            h = (h ^ reinterpret_cast<uintptr_t>(params)) * 0x100000001B3ULL;
            h = (h ^ p0)   * 0x100000001B3ULL;
            out_sig = h;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
};

} // namespace csp_turbo
