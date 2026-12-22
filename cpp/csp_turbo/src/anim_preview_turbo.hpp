#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "canvas_mt_turbo.hpp"
#include "worker_pool.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <new>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 16: Tile-Coherent Scanline & Bresenham Alpha-Zero (0x1433CE760)
//
// In live animation preview captures, CSP's polygon rasterizer (0x1433CD650)
// fills the animation camera/crop letterbox mask by calling 0x1433CE760 once
// per horizontal scanline (~1,440 scanlines x ~2,560 px = 3.7M pixels/frame),
// and stock 0x1433CE760 calls PWOffscreenLock::Seek(x,y) + PutPixelAlpha(0)
// on EVERY SINGLE PIXEL (~28% of total animation preview time!).
//
// Engine 16 replaces per-pixel Seek() with:
//   - Fast Path A (horizontal scanlines y0 == y1): 1 Seek per 256px tile +
//     memset(alpha_ptr, 0, span_bytes) -> ~250x faster!
//   - Fast Path B (general Bresenham y0 != y1): exact stock Bresenham stepping
//     with tile-bounds caching (only calls Seek when crossing a tile boundary).
// 100% bit-exact with CLIPStudioPaint.exe @ 0x1433CE760!
// ============================================================================

using DrawLineAlphaZeroFn = void(__fastcall*)(
    uint8_t*       lock,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1,
    const int32_t* clip_rect
);

using LockSeekFn = int32_t(__fastcall*)(void* lock, int32_t x, int32_t y);

struct PWOffscreenLockView {
    // Verified from 0x1433C8780 & 0x14341CA10 & 0x14341CD70:
    //   lock + 0x28..0x34: locked bounds rect [x0, y0, x1, y1]
    //   lock + 0x38:       inner tile-cursor struct:
    //     +0x18 (lock+0x50): uint8_t* tile_base
    //     +0x20 (lock+0x58): uint8_t* alpha_ptr
    //     +0x28 (lock+0x60): uint8_t* rgb_ptr
    //     +0x38 (lock+0x70): int32_t  tile_x0
    //     +0x3C (lock+0x74): int32_t  tile_y0
    //     +0x40 (lock+0x78): int32_t  tile_x1
    //     +0x44 (lock+0x7C): int32_t  tile_y1
    //     +0x48 (lock+0x80): uint32_t flags (bit 8 => read-only / skip)
    //     +0x4C (lock+0x84): int32_t  bpp (1, 2, or 4)
    //     +0x64 (lock+0x9C): int32_t  alpha_stride_x
    //     +0x68 (lock+0xA0): int32_t  alpha_stride_y
    static inline const int32_t* lock_rect(const uint8_t* lock) noexcept {
        return reinterpret_cast<const int32_t*>(lock + 0x28);
    }
    static inline uint32_t flags(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const uint32_t*>(lock + 0x80);
    }
    static inline uint8_t* tile_base(const uint8_t* lock) noexcept {
        return *reinterpret_cast<uint8_t* const*>(lock + 0x50);
    }
    static inline uint8_t* alpha_ptr(const uint8_t* lock) noexcept {
        return *reinterpret_cast<uint8_t* const*>(lock + 0x58);
    }
    static inline int32_t tile_x0(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x70);
    }
    static inline int32_t tile_y0(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x74);
    }
    static inline int32_t tile_x1(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x78);
    }
    static inline int32_t tile_y1(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x7C);
    }
    static inline int32_t bpp(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x84);
    }
    static inline int32_t alpha_sx(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0x9C);
    }
    static inline int32_t alpha_sy(const uint8_t* lock) noexcept {
        return *reinterpret_cast<const int32_t*>(lock + 0xA0);
    }
};

// Exact reference matching CLIPStudioPaint.exe @ 0x1433CE760 line-for-line (for unit tests!)
inline void ref_draw_line_alpha_zero(
    uint8_t*       lock,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1,
    const int32_t* clip_rect,
    LockSeekFn     fn_seek
) {
    if (!lock || !clip_rect || !fn_seek) return;
    if ((PWOffscreenLockView::flags(lock) & 0x100u) != 0u) return;

    const int32_t sx = (x1 < x0) ? -1 : ((x1 != x0) ? 1 : 0);
    const int32_t sy = (y1 < y0) ? -1 : ((y1 != y0) ? 1 : 0);
    const int32_t dx = x1 - x0;
    const int32_t dy = y1 - y0;
    const int32_t adx = (dx < 0) ? -dx : dx;
    const int32_t ady = (dy < 0) ? -dy : dy;

    const bool    steep = (ady > adx);
    const int32_t major = steep ? ady : adx;
    const int32_t minor = steep ? adx : ady;
    const int32_t inc_neg = 2 * minor;
    const int32_t inc_pos = 2 * (minor - major);
    int32_t       err = inc_neg - major;

    if (major < 0) return;

    int32_t x = x0;
    int32_t y = y0;
    const int32_t c0 = clip_rect[0], c1 = clip_rect[1], c2 = clip_rect[2], c3 = clip_rect[3];

    for (int64_t step = 0; step <= static_cast<int64_t>(major); ++step) {
        if (x >= c0 && x < c2 && y >= c1 && y < c3) {
            if (fn_seek(lock, x, y) != 0) {
                uint8_t* p = PWOffscreenLockView::alpha_ptr(lock);
                const int32_t bpp = PWOffscreenLockView::bpp(lock);
                if (bpp == 1)      *p = 0;
                else if (bpp == 2) *reinterpret_cast<uint16_t*>(p) = 0;
                else if (bpp == 4) *reinterpret_cast<uint32_t*>(p) = 0;
            }
        }
        if (err >= 0) {
            if (steep) x += sx;
            else       y += sy;
            err += inc_pos;
        } else {
            err += inc_neg;
        }
        if (steep) y += sy;
        else       x += sx;
    }
}

// Fast tile-coherent scanline + Bresenham alpha-zero engine (100% bit-exact!)
inline uint64_t fast_draw_line_alpha_zero(
    uint8_t*       lock,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1,
    const int32_t* clip_rect,
    LockSeekFn     fn_seek
) {
    if (!lock || !clip_rect || !fn_seek) return 0;
    if ((PWOffscreenLockView::flags(lock) & 0x100u) != 0u) return 0;

    // Intersect clip_rect with lock's locked bounds [lock+0x28..0x34]
    const int32_t* lr = PWOffscreenLockView::lock_rect(lock);
    const int32_t c0 = (clip_rect[0] > lr[0]) ? clip_rect[0] : lr[0];
    const int32_t c1 = (clip_rect[1] > lr[1]) ? clip_rect[1] : lr[1];
    const int32_t c2 = (clip_rect[2] < lr[2]) ? clip_rect[2] : lr[2];
    const int32_t c3 = (clip_rect[3] < lr[3]) ? clip_rect[3] : lr[3];
    if (c0 >= c2 || c1 >= c3) return 0;

    // ------------------------------------------------------------------------
    // FAST PATH A: Horizontal scanline (y0 == y1) -> 1 Seek per tile + memset!
    // ------------------------------------------------------------------------
    if (y0 == y1) {
        if (y0 < c1 || y0 >= c3) return 0;
        int32_t lx = (x0 <= x1) ? x0 : x1;
        int32_t rx = (x0 <= x1) ? x1 : x0;
        if (lx < c0) lx = c0;
        if (rx >= c2) rx = c2 - 1;
        if (lx > rx) return 0;

        uint64_t written = 0;
        int32_t cx = lx;
        while (cx <= rx) {
            // Check if current tile already covers (cx, y0)
            uint8_t* tbase = PWOffscreenLockView::tile_base(lock);
            int32_t  tx0   = PWOffscreenLockView::tile_x0(lock);
            int32_t  ty0   = PWOffscreenLockView::tile_y0(lock);
            int32_t  tx1   = PWOffscreenLockView::tile_x1(lock);
            int32_t  ty1   = PWOffscreenLockView::tile_y1(lock);

            uint8_t* aptr = nullptr;
            int32_t  bpp  = 0;
            int32_t  asx  = 0;

            if (tbase && cx >= tx0 && cx < tx1 && y0 >= ty0 && y0 < ty1) {
                bpp = PWOffscreenLockView::bpp(lock);
                asx = PWOffscreenLockView::alpha_sx(lock);
                const int32_t asy = PWOffscreenLockView::alpha_sy(lock);
                aptr = tbase
                     + static_cast<int64_t>(y0 - ty0) * asy
                     + static_cast<int64_t>(cx - tx0) * asx;
            } else {
                if (fn_seek(lock, cx, y0) == 0) {
                    // Tile missing/unmapped: advance past this pixel (safe fallback)
                    ++cx;
                    continue;
                }
                tx1  = PWOffscreenLockView::tile_x1(lock);
                aptr = PWOffscreenLockView::alpha_ptr(lock);
                bpp  = PWOffscreenLockView::bpp(lock);
                asx  = PWOffscreenLockView::alpha_sx(lock);
            }

            int32_t seg_end = (rx < tx1 - 1) ? rx : (tx1 - 1);
            if (seg_end < cx) seg_end = cx;
            const int32_t run = seg_end - cx + 1;

            if (aptr) {
                if (asx == bpp && (bpp == 1 || bpp == 2 || bpp == 4)) {
                    std::memset(aptr, 0, static_cast<size_t>(run) * static_cast<size_t>(bpp));
                } else if (bpp == 1) {
                    for (int32_t i = 0; i < run; ++i) aptr[static_cast<int64_t>(i) * asx] = 0;
                } else if (bpp == 2) {
                    for (int32_t i = 0; i < run; ++i) *reinterpret_cast<uint16_t*>(aptr + static_cast<int64_t>(i) * asx) = 0;
                } else if (bpp == 4) {
                    for (int32_t i = 0; i < run; ++i) *reinterpret_cast<uint32_t*>(aptr + static_cast<int64_t>(i) * asx) = 0;
                }
            }
            written += static_cast<uint64_t>(run);
            cx = seg_end + 1;
        }
        return written;
    }

    // ------------------------------------------------------------------------
    // FAST PATH B: General Bresenham (y0 != y1) with register-cached tile ptrs
    // ------------------------------------------------------------------------
    const int32_t sx = (x1 < x0) ? -1 : ((x1 != x0) ? 1 : 0);
    const int32_t sy = (y1 < y0) ? -1 : ((y1 != y0) ? 1 : 0);
    const int32_t dx = x1 - x0;
    const int32_t dy = y1 - y0;
    const int32_t adx = (dx < 0) ? -dx : dx;
    const int32_t ady = (dy < 0) ? -dy : dy;

    const bool    steep = (ady > adx);
    const int32_t major = steep ? ady : adx;
    const int32_t minor = steep ? adx : ady;
    const int32_t inc_neg = 2 * minor;
    const int32_t inc_pos = 2 * (minor - major);
    int32_t       err = inc_neg - major;

    if (major < 0) return 0;

    // Quick bbox reject against clipped lock rect
    const int32_t minx = (x0 < x1) ? x0 : x1;
    const int32_t maxx = (x0 > x1) ? x0 : x1;
    const int32_t miny = (y0 < y1) ? y0 : y1;
    const int32_t maxy = (y0 > y1) ? y0 : y1;
    if (maxx < c0 || minx >= c2 || maxy < c1 || miny >= c3) return 0;

    uint8_t* tbase = PWOffscreenLockView::tile_base(lock);
    int32_t  tx0   = PWOffscreenLockView::tile_x0(lock);
    int32_t  ty0   = PWOffscreenLockView::tile_y0(lock);
    int32_t  tx1   = PWOffscreenLockView::tile_x1(lock);
    int32_t  ty1   = PWOffscreenLockView::tile_y1(lock);
    int32_t  bpp   = PWOffscreenLockView::bpp(lock);
    int32_t  asx   = PWOffscreenLockView::alpha_sx(lock);
    int32_t  asy   = PWOffscreenLockView::alpha_sy(lock);

    int32_t  x = x0;
    int32_t  y = y0;
    uint64_t written = 0;

    for (int64_t step = 0; step <= static_cast<int64_t>(major); ++step) {
        if (x >= c0 && x < c2 && y >= c1 && y < c3) {
            if (!tbase || x < tx0 || x >= tx1 || y < ty0 || y >= ty1) {
                if (fn_seek(lock, x, y) != 0) {
                    tbase = PWOffscreenLockView::tile_base(lock);
                    tx0   = PWOffscreenLockView::tile_x0(lock);
                    ty0   = PWOffscreenLockView::tile_y0(lock);
                    tx1   = PWOffscreenLockView::tile_x1(lock);
                    ty1   = PWOffscreenLockView::tile_y1(lock);
                    bpp   = PWOffscreenLockView::bpp(lock);
                    asx   = PWOffscreenLockView::alpha_sx(lock);
                    asy   = PWOffscreenLockView::alpha_sy(lock);
                } else {
                    tbase = nullptr;
                }
            }
            if (tbase) {
                uint8_t* p = tbase
                           + static_cast<int64_t>(y - ty0) * asy
                           + static_cast<int64_t>(x - tx0) * asx;
                if (bpp == 1)      *p = 0;
                else if (bpp == 2) *reinterpret_cast<uint16_t*>(p) = 0;
                else if (bpp == 4) *reinterpret_cast<uint32_t*>(p) = 0;
                ++written;
            }
        }
        if (err >= 0) {
            if (steep) x += sx;
            else       y += sy;
            err += inc_pos;
        } else {
            err += inc_neg;
        }
        if (steep) y += sy;
        else       x += sx;
    }
    return written;
}

// ============================================================================
// ENGINE 17: Single-BitBlt Batched Canvas/UI Screen Blit (0x141B443A0)
//
// Stock CSP @ 0x141B443A0 blits a canvas/UI PWOffscreen to the window HDC by
// calling StretchDIBits ONCE PER 256x256 TILE (40-60 kernel/DWM flushes per
// frame = ~15% of animation preview and ~22% of canvas draw/zoom!).
//
// Engine 17 scopes a thread-local top-down 32bpp DIBSection stage around
// 0x141B443A0 and intercepts GDI32!StretchDIBits + GDI32!SelectClipRgn via
// self-verifying IAT hooks:
//   - Each 1:1 top-down 32bpp SRCCOPY tile copies directly into the RAM stage
//     (~15 us for a full 2560x1440 frame!).
//   - Before SelectClipRgn changes/clears clipping, OR when 0x141B443A0 ends,
//     flushes the entire staged region with ONE BitBlt (or minimal per-tile
//     BitBlts if the dirty tile set is non-rectangular, guaranteeing zero
//     overdraw outside tiles!).
// ============================================================================

using ScreenBlitFn = void(__fastcall*)(
    void*          dc_wrapper,
    const int32_t* dst_pt,
    void*          offscreen,
    const int32_t* src_pt,
    const int32_t* size_wh,
    double         scale
);

using StretchDIBitsFn = int(WINAPI*)(
    HDC, int, int, int, int, int, int, int, int,
    const VOID*, const BITMAPINFO*, UINT, DWORD
);

using SelectClipRgnFn = int(WINAPI*)(HDC, HRGN);

struct BlitTileRect {
    int32_t x0, y0, x1, y1;
};

struct TlsBlitStage {
    using DwmFlushFn = HRESULT(WINAPI*)();
    using DwmGetTimingFn = HRESULT(WINAPI*)(HWND, void*);

    // Minimal exact Win32 DWM_TIMING_INFO prefix (dwmapi.h, size = 292 bytes on x64 with #pragma pack(1))
#pragma pack(push, 1)
    struct DwmTimingInfo {
        uint32_t cbSize;
        uint32_t rateRefresh_num;
        uint32_t rateRefresh_den;
        uint32_t rateCompose_num;
        uint32_t rateCompose_den;
        uint64_t qpcVBlank;
        uint64_t cRefresh;
        uint32_t cDXRefresh;
        uint64_t qpcCompose;
        uint64_t cFrame;
        uint32_t cDXPresent;
        uint64_t cRefreshFrame;
        uint64_t cFrameSubmitted;
        uint32_t cDXPresentSubmitted;
        uint64_t cFrameConfirmed;
        uint32_t cDXPresentConfirmed;
        uint64_t cRefreshConfirmed;
        uint32_t cDXRefreshConfirmed;
        uint64_t cFramesLate;
        uint32_t cFramesOutstanding;
        uint64_t cFrameDisplayed;
        uint64_t qpcFrameDisplayed;
        uint64_t cRefreshFrameDisplayed;
        uint64_t cFrameComplete;
        uint64_t qpcFrameComplete;
        uint64_t cFramePending;
        uint64_t qpcFramePending;
        uint64_t cFramesDisplayed;
        uint64_t cFramesComplete;
        uint64_t cFramesPending;
        uint64_t cFramesAvailable;
        uint64_t cFramesDropped;
        uint64_t cFramesMissed;
        uint64_t cRefreshNextDisplayed;
        uint64_t cRefreshNextPresented;
        uint64_t cRefreshesDisplayed;
        uint64_t cRefreshesPresented;
        uint64_t cRefreshStarted;
        uint64_t cPixelsReceived;
        uint64_t cPixelsDrawn;
        uint64_t cBuffersEmpty;
        uint64_t qpcRefreshPeriod;
        uint64_t cRefreshCurrent;
        uint64_t cFrameCurrent;
        uint64_t cRefreshCurrent2; // padding safety for exact sizeof
    };
#pragma pack(pop)

    HDC       mem_dc  = nullptr;
    HBITMAP   dib     = nullptr;
    HGDIOBJ   old_bmp = nullptr;
    HRGN      sys_rgn = nullptr;
    uint32_t* bits    = nullptr;
    int32_t   cap_w   = 0;
    int32_t   cap_h   = 0;

    bool      active             = false;
    bool      vsync_playback     = false;
    uint32_t  vsync_min_px       = 400000;
    uint32_t  vsync_coalesce_ms  = 14;
    uint32_t  vsync_guard_ms     = 1;
    int64_t   last_vsync_qpc     = 0;
    int64_t   last_flush_qpc     = 0;
    int64_t   qpc_freq           = 0;
    HDC       target_hdc         = nullptr;
    int32_t   origin_x           = 0;
    int32_t   origin_y           = 0;
    int32_t   stage_w            = 0;
    int32_t   stage_h            = 0;
    int32_t   min_x              = INT_MAX;
    int32_t   min_y              = INT_MAX;
    int32_t   max_x              = INT_MIN;
    int32_t   max_y              = INT_MIN;
    int64_t   covered_pixels     = 0;
    int32_t   tile_count         = 0;
    bool      used_nt_stream     = false;
    BlitTileRect rects[256]{};
    // v3.7.38 Engine 71v2 / v3.7.40 Engine 71v3: Persistent screen-sync + adaptive motion fast-copy state
    HWND      last_present_hwnd    = nullptr;
    int32_t   last_dst_x0          = 0;
    int32_t   last_dst_y0          = 0;
    int32_t   last_cw              = 0;
    int32_t   last_ch              = 0;
    uint64_t  last_present_epoch   = 0;
    int64_t   last_full_sync_qpc   = 0;
    bool      last_clip_valid      = false;
    RECT      last_clip_rc{};
    uint64_t  last_child_clip_hash = 0;
    int64_t   last_present_qpc     = 0;
    uint32_t  pan_high_streak      = 0;
    uint32_t  motion_fast_seq      = 0;
    uint32_t  small_dib_streak     = 0;

    static inline void resolve_dwm_fns(DwmFlushFn& out_flush, DwmGetTimingFn& out_timing) noexcept {
        static std::atomic<int>            inited{0};
        static std::atomic<DwmFlushFn>     fn_flush{nullptr};
        static std::atomic<DwmGetTimingFn> fn_timing{nullptr};
        if (inited.load(std::memory_order_acquire) == 0) {
            HMODULE hm = GetModuleHandleW(L"dwmapi.dll");
            if (!hm) hm = LoadLibraryW(L"dwmapi.dll");
            DwmFlushFn     ff = hm ? reinterpret_cast<DwmFlushFn>(GetProcAddress(hm, "DwmFlush")) : nullptr;
            DwmGetTimingFn ft = hm ? reinterpret_cast<DwmGetTimingFn>(GetProcAddress(hm, "DwmGetCompositionTimingInfo")) : nullptr;
            fn_flush.store(ff, std::memory_order_release);
            fn_timing.store(ft, std::memory_order_release);
            inited.store(1, std::memory_order_release);
        }
        out_flush  = fn_flush.load(std::memory_order_acquire);
        out_timing = fn_timing.load(std::memory_order_acquire);
    }

    // Phase-aware tear-free VSync guard (v3.3.3):
    // Unconditional DwmFlush() stalled 8-16ms whenever a frame crossed a VBlank (~14.4% of playback!).
    // With DwmGetCompositionTimingInfo (5 us, zero sleep), we check exact time remaining until DWM's
    // next VBlank snapshot:
    //   - If > vsync_guard_ms (default 3ms) remain (~82% of frames on 60Hz): ZERO SLEEP! Our single
    //     atomic BitBlt (~1ms) + GdiFlush() completes cleanly before DWM reads the window surface!
    //   - Only inside the <= 3ms danger zone (~18% of frames): call DwmFlush() (sleeps 0..3ms max, avg 1.5ms!).
    // Result: ~30x lower average VSync stall (0.27ms vs 8.3ms) while remaining 100% tear-free!
    bool maybe_dwm_vsync(int64_t area_px, TurboStats& stats, bool track) noexcept {
        if (!vsync_playback || area_px < static_cast<int64_t>(vsync_min_px)) return false;
        if (vsync_guard_ms == 0) {
            if (track) stats.screen_blit_vsync_skipped_safe.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        DwmFlushFn fn_flush = nullptr;
        DwmGetTimingFn fn_timing = nullptr;
        resolve_dwm_fns(fn_flush, fn_timing);
        if (!fn_flush) return false;
        if (qpc_freq == 0) {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            qpc_freq = (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        // v3.4.2 Adaptive Slow-Frame Guard: if this frame already took >= 12ms since the last present
        // (active scrubbing or heavy <80fps frame), NEVER add extra DwmFlush() stall — Windows DWM
        // already double-buffers the surface! Eliminates 85 samples of DwmFlush stalls during scrubbing/playback.
        const int64_t prev_flush = last_flush_qpc;
        last_flush_qpc = now.QuadPart;
        const int64_t slow_ticks = (qpc_freq * 12LL) / 1000LL;
        if (prev_flush == 0 || (now.QuadPart - prev_flush) >= slow_ticks) {
            if (track) stats.screen_blit_vsync_skipped_safe.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const int64_t min_ticks = (qpc_freq * static_cast<int64_t>(vsync_coalesce_ms)) / 1000LL;
        if (last_vsync_qpc != 0 && (now.QuadPart - last_vsync_qpc) < min_ticks) {
            return false;
        }

        // Phase check via DwmGetCompositionTimingInfo (sizeof(DWM_TIMING_INFO) == 292 on Windows x64!)
        if (fn_timing && vsync_guard_ms < 16) {
            alignas(8) uint8_t ti_buf[320]{};
            // Official Windows SDK DWM_TIMING_INFO::cbSize == 292 (pack(1))
            constexpr uint32_t kDwmTimingInfoSize = 292u;
            std::memcpy(ti_buf, &kDwmTimingInfoSize, 4);
            if (SUCCEEDED(fn_timing(nullptr, ti_buf))) {
                // Verified Windows SDK offsets (pack(1)):
                //   +0x14 (20): QPC_TIME qpcVBlank
                //   +0x28 (40): QPC_TIME qpcCompose
                //   +0x94 (148) or wait: compute exact refresh period from rateRefresh at +0x04/+0x08!
                uint32_t r_num = 0, r_den = 0;
                uint64_t qpc_vblank = 0;
                std::memcpy(&r_num, ti_buf + 4, 4);
                std::memcpy(&r_den, ti_buf + 8, 4);
                std::memcpy(&qpc_vblank, ti_buf + 20, 8);
                if (r_num > 0 && r_den > 0 && qpc_vblank > 0) {
                    const int64_t period_ticks = (qpc_freq * static_cast<int64_t>(r_den)) / static_cast<int64_t>(r_num);
                    if (period_ticks > 0) {
                        // v3.7.6: On high-refresh displays (> 85 Hz, e.g. 120/144/165/240Hz), DWM already
                        // presents tear-free every <= 11.7ms and calling DwmFlush() on mixed-Hz multi-monitor
                        // setups (e.g. 165Hz main + 60Hz pen display) stalls ~16-24ms in ALPC!
                        if (period_ticks < (qpc_freq / 85LL)) {
                            if (track) stats.screen_blit_vsync_skipped_safe.fetch_add(1, std::memory_order_relaxed);
                            return false;
                        }
                        int64_t guard_ticks = (qpc_freq * static_cast<int64_t>(vsync_guard_ms)) / 1000LL;
                        // High-Hz clamp (e.g. 165 Hz = 6.06ms, 240 Hz = 4.16ms): never guard more than 20% of a refresh cycle!
                        const int64_t max_guard = period_ticks / 5LL;
                        if (guard_ticks > max_guard) guard_ticks = max_guard;
                        int64_t post_vblank = qpc_freq / 5000LL; // 0.2ms
                        const int64_t max_post = period_ticks / 20LL;
                        if (post_vblank > max_post) post_vblank = max_post;

                        const int64_t delta = now.QuadPart - static_cast<int64_t>(qpc_vblank);
                        int64_t phase = delta % period_ticks;
                        if (phase < 0) phase += period_ticks;
                        const int64_t rem_to_vblank = period_ticks - phase;
                        if (rem_to_vblank > guard_ticks && phase >= post_vblank) {
                            // Safely outside the VBlank danger zone -> 0ms sleep, atomic single BitBlt completes before VBlank!
                            if (track) stats.screen_blit_vsync_skipped_safe.fetch_add(1, std::memory_order_relaxed);
                            return false;
                        }
                    }
                }
            }
        }

        if (SUCCEEDED(fn_flush())) {
            LARGE_INTEGER after{};
            QueryPerformanceCounter(&after);
            last_vsync_qpc = after.QuadPart;
            if (track) stats.screen_blit_vsync_flushes.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    ~TlsBlitStage() { destroy(); }

    void destroy() noexcept {
        if (mem_dc) {
            if (old_bmp) { SelectObject(mem_dc, old_bmp); old_bmp = nullptr; }
            if (dib)     { DeleteObject(dib); dib = nullptr; }
            DeleteDC(mem_dc);
            mem_dc = nullptr;
        }
        if (sys_rgn) {
            DeleteObject(sys_rgn);
            sys_rgn = nullptr;
        }
        bits = nullptr;
        cap_w = cap_h = 0;
        last_present_hwnd = nullptr;
        last_present_epoch = 0;
        last_full_sync_qpc = 0;
        last_clip_valid = false;
        last_child_clip_hash = 0;
        last_present_qpc = 0;
        pan_high_streak = 0;
        motion_fast_seq = 0;
        small_dib_streak = 0;
    }

    bool ensure(HDC ref_hdc, int32_t w, int32_t h) noexcept {
        if (w <= 0 || h <= 0 || w > 8192 || h > 4608) return false;
        const int32_t nw = ((w + 255) & ~255);
        const int32_t nh = ((h + 255) & ~255);
        bool want_shrink = false;
        if (mem_dc && dib && bits && w <= cap_w && h <= cap_h) {
            // High-water DIB shrink: if a large canvas (e.g. 8K -> 144 MB DIB) grew this TLS stage
            // and the user switched to a much smaller canvas (<= 25% area for 32 consecutive blits),
            // shrink the DIB down cleanly to reclaim 100+ MB of stuck GDI memory!
            const int64_t cap_area = static_cast<int64_t>(cap_w) * static_cast<int64_t>(cap_h);
            const int64_t req_area = static_cast<int64_t>(nw) * static_cast<int64_t>(nh);
            if (cap_area >= (2048LL * 2048LL) && req_area * 4LL <= cap_area) {
                if (++small_dib_streak < 32u) return true;
                want_shrink = true;
            } else {
                small_dib_streak = 0u;
                return true;
            }
        }
        small_dib_streak = 0u;

        const int32_t alloc_w = want_shrink ? nw : ((nw > cap_w) ? nw : cap_w);
        const int32_t alloc_h = want_shrink ? nh : ((nh > cap_h) ? nh : cap_h);
        if (alloc_w > 8192 || alloc_h > 4608) return false;

        if (!mem_dc) {
            mem_dc = CreateCompatibleDC(ref_hdc);
            if (!mem_dc) return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = alloc_w;
        bmi.bmiHeader.biHeight      = -alloc_h; // top-down 32bpp BGRA
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* new_bits = nullptr;
        HBITMAP new_dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &new_bits, nullptr, 0);
        if (!new_dib || !new_bits) {
            if (new_dib) DeleteObject(new_dib);
            return false;
        }

        HGDIOBJ prev = SelectObject(mem_dc, new_dib);
        if (!old_bmp) {
            old_bmp = prev;
        } else if (dib) {
            DeleteObject(dib);
        }
        dib   = new_dib;
        bits  = reinterpret_cast<uint32_t*>(new_bits);
        cap_w = alloc_w;
        cap_h = alloc_h;
        last_present_hwnd = nullptr;
        last_present_epoch = 0;
        last_full_sync_qpc = 0;
        last_clip_valid = false;
        last_child_clip_hash = 0;
        last_present_qpc = 0;
        pan_high_streak = 0;
        motion_fast_seq = 0;
        return true;
    }

    void reset_tiles() noexcept {
        min_x = INT_MAX;
        min_y = INT_MAX;
        max_x = INT_MIN;
        max_y = INT_MIN;
        covered_pixels = 0;
        tile_count = 0;
        used_nt_stream = false;
    }

    void flush(TurboStats& stats, bool track) noexcept {
        if (tile_count <= 0 || !target_hdc || !mem_dc) {
            reset_tiles();
            return;
        }
        if (used_nt_stream) {
            _mm_sfence();
            used_nt_stream = false;
        }

        const int32_t bw = max_x - min_x;
        const int32_t bh = max_y - min_y;
        const int64_t bbox_area = static_cast<int64_t>(bw) * static_cast<int64_t>(bh);

        // VSync-locked playback presentation: align the canvas BitBlt to DWM's clean
        // post-VBlank window and flush GDI immediately so the full frame lands atomically
        // without horizontal tearing!
        const bool did_vsync = maybe_dwm_vsync(bbox_area, stats, track);

        uint64_t blts = 0;
        if (bw > 0 && bh > 0 && covered_pixels == bbox_area) {
            // 100% solid rectangular tile coverage -> ONE single BitBlt!
            BitBlt(target_hdc, origin_x + min_x, origin_y + min_y, bw, bh,
                   mem_dc, min_x, min_y, SRCCOPY);
            blts = 1;
        } else {
            // Non-rectangular / partial dirty tiles -> preserve untouched pixels exactly!
            for (int32_t i = 0; i < tile_count; ++i) {
                const auto& r = rects[i];
                BitBlt(target_hdc, origin_x + r.x0, origin_y + r.y0,
                       r.x1 - r.x0, r.y1 - r.y0,
                       mem_dc, r.x0, r.y0, SRCCOPY);
            }
            blts = static_cast<uint64_t>(tile_count);
        }

        if (did_vsync || (vsync_playback && bbox_area >= static_cast<int64_t>(vsync_min_px))) {
            GdiFlush();
        }

        if (track) {
            stats.screen_blit_batches.fetch_add(1, std::memory_order_relaxed);
            stats.screen_blit_tiles_batched.fetch_add(static_cast<uint64_t>(tile_count), std::memory_order_relaxed);
            stats.screen_blit_bitblts.fetch_add(blts, std::memory_order_relaxed);
        }
        reset_tiles();
    }
};

class ScreenBlitBatcher {
public:
    static inline TlsBlitStage& tls() noexcept {
        static thread_local std::unique_ptr<TlsBlitStage> s_ptr;
        if (!s_ptr) s_ptr.reset(new TlsBlitStage());
        return *s_ptr;
    }

    static bool patch_iat_slot(void** slot, void* expected_orig, void* detour) noexcept {
        if (!slot || !expected_orig || !detour) return false;
        if (*slot != expected_orig) return false;
        DWORD old_prot = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
        *slot = detour;
        DWORD dummy = 0;
        VirtualProtect(slot, sizeof(void*), old_prot, &dummy);
        return true;
    }

    static bool stage_tile_if_eligible(
        HDC               hdc,
        int               xDest,
        int               yDest,
        int               DestWidth,
        int               DestHeight,
        int               xSrc,
        int               ySrc,
        int               SrcWidth,
        int               SrcHeight,
        const VOID*       lpBits,
        const BITMAPINFO* lpbmi,
        UINT              iUsage,
        DWORD             rop,
        TurboStats&       stats,
        bool              track
    ) noexcept {
        auto& st = tls();
        if (!st.active || hdc != st.target_hdc) return false;

        if (DestWidth != SrcWidth || DestHeight != SrcHeight ||
            DestWidth <= 0 || DestHeight <= 0 ||
            rop != SRCCOPY || iUsage != DIB_RGB_COLORS ||
            !lpBits || !lpbmi ||
            lpbmi->bmiHeader.biBitCount != 32 ||
            lpbmi->bmiHeader.biCompression != BI_RGB ||
            lpbmi->bmiHeader.biHeight >= 0) {
            if (st.tile_count > 0) st.flush(stats, track);
            return false;
        }

        const int32_t src_w = lpbmi->bmiHeader.biWidth;
        const int32_t src_h = -lpbmi->bmiHeader.biHeight;
        if (ySrc != 0 || SrcHeight != src_h || xSrc < 0 || xSrc + SrcWidth > src_w) {
            if (st.tile_count > 0) st.flush(stats, track);
            return false;
        }

        const int32_t dx = xDest - st.origin_x;
        const int32_t dy = yDest - st.origin_y;
        if (dx < 0 || dy < 0 || dx + DestWidth > st.stage_w || dy + DestHeight > st.stage_h) {
            if (st.tile_count > 0) st.flush(stats, track);
            return false;
        }

        if (st.tile_count >= 256) {
            st.flush(stats, track);
        }

        const auto* src_px = reinterpret_cast<const uint32_t*>(lpBits) + xSrc;
        uint32_t*   dst_px = st.bits + static_cast<int64_t>(dy) * st.cap_w + dx;
        const int32_t dst_stride = st.cap_w;

        // Inline AVX2 128-byte-per-step copy eliminates 8,000+ per-row CRT memcpy calls/frame.
        // v3.5.1: On large full-viewport stages (>= 1MP, e.g. 3413x1920 = 26 MB which blows L2/L3),
        // use non-temporal AVX2 streaming stores (_mm256_stream_si256) on 32-byte aligned rows to
        // eliminate 26 MB/frame of RFO DRAM reads (cuts staging DRAM traffic in half!) + 1 sfence at flush.
        if (DestWidth >= 32) {
            const int32_t w32 = DestWidth & ~31;
            const int32_t rem = DestWidth - w32;
            const size_t  rem_bytes = static_cast<size_t>(rem) * 4u;
            const size_t stage_bytes = static_cast<size_t>(std::max<int64_t>(0LL, static_cast<int64_t>(st.stage_w) * static_cast<int64_t>(st.stage_h))) * 4ULL;
            const bool can_stream =
                should_use_nt_stream_for_frame(stage_bytes, detect_l3_cache_bytes()) &&
                ((reinterpret_cast<uintptr_t>(dst_px) & 31u) == 0u) &&
                ((dst_stride & 7) == 0);
            if (can_stream) {
                st.used_nt_stream = true;
                for (int32_t row = 0; row < DestHeight; ++row) {
                    const uint32_t* s = src_px;
                    uint32_t*       d = dst_px;
                    for (int32_t x = 0; x < w32; x += 32) {
                        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 0));
                        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 8));
                        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 16));
                        const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 24));
                        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 0),  v0);
                        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 8),  v1);
                        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 16), v2);
                        _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 24), v3);
                    }
                    if (rem > 0) {
                        std::memcpy(d + w32, s + w32, rem_bytes);
                    }
                    src_px += src_w;
                    dst_px += dst_stride;
                }
            } else {
                for (int32_t row = 0; row < DestHeight; ++row) {
                    const uint32_t* s = src_px;
                    uint32_t*       d = dst_px;
                    for (int32_t x = 0; x < w32; x += 32) {
                        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 0));
                        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 8));
                        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 16));
                        const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 24));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 0),  v0);
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 8),  v1);
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 16), v2);
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 24), v3);
                    }
                    if (rem > 0) {
                        std::memcpy(d + w32, s + w32, rem_bytes);
                    }
                    src_px += src_w;
                    dst_px += dst_stride;
                }
            }
        } else {
            const size_t row_bytes = static_cast<size_t>(DestWidth) * 4u;
            for (int32_t row = 0; row < DestHeight; ++row) {
                std::memcpy(dst_px, src_px, row_bytes);
                src_px += src_w;
                dst_px += dst_stride;
            }
        }

        if (dx < st.min_x) st.min_x = dx;
        if (dy < st.min_y) st.min_y = dy;
        if (dx + DestWidth  > st.max_x) st.max_x = dx + DestWidth;
        if (dy + DestHeight > st.max_y) st.max_y = dy + DestHeight;
        st.covered_pixels += static_cast<int64_t>(DestWidth) * static_cast<int64_t>(DestHeight);
        st.rects[st.tile_count++] = BlitTileRect{ dx, dy, dx + DestWidth, dy + DestHeight };
        return true;
    }
};

// ============================================================================
// ENGINE 17v5 (v3.5.3): 8-Core Direct Parallel ScreenBlitOffscreenToHDC
//
// Live v3.5.2 profiling showed single-threaded StretchDIBits -> stage_tile
// copying 26 MB/frame on 1 thread was the #1 UI CPU hotspot (20.8% total!).
//
// Engine 17v5 bypasses the 100-tile single-threaded loop inside 0x141B443A0
// for large 8-bit BGRX offscreens (>= 262,144 px):
//   - Splits [cy0, cy1) along exact tile_h (256px) boundaries into up to 8 bands.
//   - Dispatches g_pfor_pool: each core acquires its own read-only TileAccessor
//     lock on its disjoint band and streams tile rows straight into st.bits
//     using AVX2 _mm256_stream_si256 (zero RFO cache pollution!).
//   - Preserves exact child-window clipping (RB-tree at os_win+0x9B8) via
//     SaveDC + ExcludeClipRect + RestoreDC (zero CreateRectRgn/CombineRgn churn!).
//   - Emits ONE _mm_sfence() + ONE BitBlt!
//   - Cleanly aborts to stock orig_screen_blit on any non-8-bit/sparse/D2D edge case.
// ============================================================================

// Pure testable AVX2 tile-row copier (Engine 17v6: per-row 32-byte aligned NT-streaming on ALL window widths!)
inline bool copy_bgrx_tile_rows_avx2(
    const uint8_t* __restrict src_bytes,
    int32_t                   src_stride_bytes,
    uint32_t* __restrict      dst_px,
    int32_t                   dst_stride_px,
    int32_t                   width_px,
    int32_t                   height_px,
    bool                      use_nt_stream
) noexcept {
    if (!src_bytes || !dst_px || width_px <= 0 || height_px <= 0) return false;
    const bool can_stream =
        use_nt_stream &&
        width_px >= 40 &&
        ((reinterpret_cast<uintptr_t>(dst_px) & 3u) == 0u);

    if (can_stream) {
        for (int32_t r = 0; r < height_px; ++r) {
            const auto* s = reinterpret_cast<const uint32_t*>(src_bytes);
            uint32_t*   d = dst_px;
            int32_t     x = 0;

            const uintptr_t mis_bytes = reinterpret_cast<uintptr_t>(d) & 31u;
            if (mis_bytes != 0u) {
                const int32_t head_px = static_cast<int32_t>((32u - mis_bytes) >> 2);
                for (; x < head_px; ++x) d[x] = s[x];
            }

            const int32_t rem_after_head = width_px - x;
            const int32_t end32 = x + (rem_after_head & ~31);
            for (; x < end32; x += 32) {
                const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 0));
                const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 8));
                const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 16));
                const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 24));
                _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 0),  v0);
                _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 8),  v1);
                _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 16), v2);
                _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x + 24), v3);
            }
            for (; x + 8 <= width_px; x += 8) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x));
                _mm256_stream_si256(reinterpret_cast<__m256i*>(d + x), v);
            }
            if (x < width_px) {
                std::memcpy(d + x, s + x, static_cast<size_t>(width_px - x) * 4u);
            }
            src_bytes += src_stride_bytes;
            dst_px    += dst_stride_px;
        }
        return true;
    }

    if (width_px >= 32) {
        const int32_t w32 = width_px & ~31;
        const int32_t rem = width_px - w32;
        const size_t  rem_bytes = static_cast<size_t>(rem) * 4u;
        for (int32_t r = 0; r < height_px; ++r) {
            const auto* s = reinterpret_cast<const uint32_t*>(src_bytes);
            uint32_t*   d = dst_px;
            for (int32_t x = 0; x < w32; x += 32) {
                const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 0));
                const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 8));
                const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 16));
                const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 24));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 0),  v0);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 8),  v1);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 16), v2);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x + 24), v3);
            }
            if (rem > 0) {
                std::memcpy(d + w32, s + w32, rem_bytes);
            }
            src_bytes += src_stride_bytes;
            dst_px    += dst_stride_px;
        }
        return false;
    }

    const size_t row_bytes = static_cast<size_t>(width_px) * 4u;
    for (int32_t r = 0; r < height_px; ++r) {
        std::memcpy(dst_px, src_bytes, row_bytes);
        src_bytes += src_stride_bytes;
        dst_px    += dst_stride_px;
    }
    return false;
}

// Engine 71v2 (v3.7.38): Pure testable L3-hot AVX2 compare-and-copy for BGRX tiles.
// Compares incoming tile rows against previous frame pixels already sitting in st.bits:
//   - Completely identical rows execute ZERO stores (pure read-only L3 scan -> ~2x faster!).
//   - On the first differing BGR pixel (0x00FFFFFF mask, ignoring padding X byte), writes that row
//     and blasts all remaining rows via copy_bgrx_tile_rows_avx2 at full speed!
// Returns true iff ANY pixel in BGR channels (0x00FFFFFF) differed from previous dst_px contents.
inline bool copy_bgrx_tile_rows_diff_avx2(
    const uint8_t* __restrict src_bytes,
    int32_t                   src_stride_bytes,
    uint32_t* __restrict      dst_px,
    int32_t                   dst_stride_px,
    int32_t                   width_px,
    int32_t                   height_px
) noexcept {
    if (!src_bytes || !dst_px || width_px <= 0 || height_px <= 0) return false;
    const __m256i mask_bgr = _mm256_set1_epi32(0x00FFFFFF);
    const int32_t w32 = width_px & ~31;
    const int32_t w8  = width_px & ~7;

    for (int32_t r = 0; r < height_px; ++r) {
        const auto* s = reinterpret_cast<const uint32_t*>(src_bytes);
        uint32_t*   d = dst_px;
        __m256i row_diff_v = _mm256_setzero_si256();
        uint32_t row_diff_s = 0u;

        int32_t x = 0;
        for (; x < w32; x += 32) {
            const __m256i s0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 0));
            const __m256i s1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 8));
            const __m256i s2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 16));
            const __m256i s3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x + 24));
            const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x + 0));
            const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x + 8));
            const __m256i d2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x + 16));
            const __m256i d3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x + 24));
            const __m256i x01 = _mm256_or_si256(_mm256_xor_si256(s0, d0), _mm256_xor_si256(s1, d1));
            const __m256i x23 = _mm256_or_si256(_mm256_xor_si256(s2, d2), _mm256_xor_si256(s3, d3));
            row_diff_v = _mm256_or_si256(row_diff_v, _mm256_or_si256(x01, x23));
        }
        for (; x < w8; x += 8) {
            const __m256i sv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + x));
            const __m256i dv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + x));
            row_diff_v = _mm256_or_si256(row_diff_v, _mm256_xor_si256(sv, dv));
        }
        for (; x < width_px; ++x) {
            row_diff_s |= (s[x] ^ d[x]);
        }

        const bool any32_diff = (_mm256_testz_si256(row_diff_v, row_diff_v) == 0) || (row_diff_s != 0u);
        if (any32_diff) {
            const __m256i bgr_v = _mm256_and_si256(row_diff_v, mask_bgr);
            const bool bgr_diff = (_mm256_testz_si256(bgr_v, bgr_v) == 0) || ((row_diff_s & 0x00FFFFFFu) != 0u);
            if (bgr_diff) {
                // Found real visible BGR difference -> copy this row + all remaining rows at full AVX2 speed!
                copy_bgrx_tile_rows_avx2(src_bytes, src_stride_bytes, dst_px, dst_stride_px, width_px, height_px - r, false);
                return true;
            }
            // Only unused X byte differed -> sync this row to keep st.bits exact without flagging visible change
            std::memcpy(d, s, static_cast<size_t>(width_px) * 4u);
        }
        src_bytes += src_stride_bytes;
        dst_px    += dst_stride_px;
    }
    return false;
}

struct DirtyTileSpanPlan {
    static constexpr uint32_t kMaxSpans = 16u;
    uint32_t     changed_tiles = 0;
    uint32_t     total_tiles   = 0;
    uint32_t     span_count    = 0;
    BlitTileRect spans[kMaxSpans]{};
    BlitTileRect bbox{ 0, 0, 0, 0 };
    int64_t      dirty_px      = 0;
    uint8_t      mode          = 3; // 0=skip, 1=partial_spans, 2=bbox, 3=full
};

inline DirtyTileSpanPlan build_dirty_tile_span_plan(
    const uint64_t dirty_bits[6],
    int32_t        grid_w,
    int32_t        grid_h,
    int32_t        tx_first,
    int32_t        ty_first,
    int32_t        cx0,
    int32_t        cy0,
    int32_t        cw,
    int32_t        ch,
    int32_t        tile_w,
    int32_t        tile_h
) noexcept {
    DirtyTileSpanPlan plan{};
    if (grid_w <= 0 || grid_h <= 0 || cw <= 0 || ch <= 0 || tile_w <= 0 || tile_h <= 0) {
        plan.mode = 3;
        return plan;
    }
    plan.total_tiles = static_cast<uint32_t>(grid_w * grid_h);
    const int64_t full_area = static_cast<int64_t>(cw) * static_cast<int64_t>(ch);
    int32_t bb_x0 = cw, bb_y0 = ch, bb_x1 = 0, bb_y1 = 0;
    bool overflow_spans = false;

    auto is_dirty = [&](int32_t rx, int32_t ry) noexcept -> bool {
        const uint32_t bit = static_cast<uint32_t>(ry * grid_w + rx);
        if (bit >= 384u) return true;
        return ((dirty_bits[bit >> 6] >> (bit & 63u)) & 1ULL) != 0ULL;
    };

    for (int32_t ry = 0; ry < grid_h; ++ry) {
        const int32_t ty = ty_first + ry;
        const int32_t py0 = std::max<int32_t>(0, ty * tile_h - cy0);
        const int32_t py1 = std::min<int32_t>(ch, (ty + 1) * tile_h - cy0);
        if (py1 <= py0) continue;

        int32_t rx = 0;
        while (rx < grid_w) {
            if (!is_dirty(rx, ry)) { ++rx; continue; }
            const int32_t rx0 = rx;
            while (rx < grid_w && is_dirty(rx, ry)) {
                ++plan.changed_tiles;
                ++rx;
            }
            const int32_t rx1 = rx - 1;
            const int32_t px0 = std::max<int32_t>(0, (tx_first + rx0) * tile_w - cx0);
            const int32_t px1 = std::min<int32_t>(cw, (tx_first + rx1 + 1) * tile_w - cx0);
            if (px1 <= px0) continue;

            if (px0 < bb_x0) bb_x0 = px0;
            if (py0 < bb_y0) bb_y0 = py0;
            if (px1 > bb_x1) bb_x1 = px1;
            if (py1 > bb_y1) bb_y1 = py1;
            plan.dirty_px += static_cast<int64_t>(px1 - px0) * static_cast<int64_t>(py1 - py0);

            // Vertically merge with immediately preceding span if exact same [px0, px1] and touching py0!
            bool merged_v = false;
            if (!overflow_spans && plan.span_count > 0) {
                for (uint32_t si = plan.span_count; si > 0; --si) {
                    auto& prev = plan.spans[si - 1];
                    if (prev.y1 == py0 && prev.x0 == px0 && prev.x1 == px1) {
                        prev.y1 = py1;
                        merged_v = true;
                        break;
                    }
                    if (prev.y1 < py0) break;
                }
            }
            if (!merged_v) {
                if (plan.span_count < DirtyTileSpanPlan::kMaxSpans) {
                    plan.spans[plan.span_count++] = BlitTileRect{ px0, py0, px1, py1 };
                } else {
                    overflow_spans = true;
                }
            }
        }
    }

    if (plan.changed_tiles == 0 || bb_x1 <= bb_x0 || bb_y1 <= bb_y0) {
        plan.mode = 0;
        plan.bbox = BlitTileRect{ 0, 0, 0, 0 };
        return plan;
    }

    plan.bbox = BlitTileRect{ bb_x0, bb_y0, bb_x1, bb_y1 };
    const int64_t bbox_area = static_cast<int64_t>(bb_x1 - bb_x0) * static_cast<int64_t>(bb_y1 - bb_y0);

    if (!overflow_spans && plan.span_count >= 1u && plan.span_count <= 12u &&
        plan.dirty_px * 2LL < full_area &&
        (plan.span_count == 1u || plan.dirty_px * 4LL < bbox_area * 3LL)) {
        plan.mode = 1;
    } else if (bbox_area * 5LL < full_area * 4LL) {
        plan.mode = 2;
    } else {
        plan.mode = 3;
    }
    return plan;
}

// Verified MSVC std::map RB-tree node at os_win + 0x9B8 (0x141B4445B..0x141B4463A)
struct OsWinChildMapNode {
    OsWinChildMapNode* left;      // +0x00
    OsWinChildMapNode* parent;    // +0x08
    OsWinChildMapNode* right;     // +0x10
    uint8_t            color;     // +0x18
    uint8_t            is_nil;    // +0x19
    uint8_t            pad1A[2];
    int32_t            child_id;  // +0x1C
    uint8_t            pad20[8];
    int32_t            skip_flag; // +0x28
};
static_assert(offsetof(OsWinChildMapNode, is_nil)    == 0x19, "child map is_nil offset");
static_assert(offsetof(OsWinChildMapNode, child_id)  == 0x1C, "child map child_id offset");
static_assert(offsetof(OsWinChildMapNode, skip_flag) == 0x28, "child map skip_flag offset");

// Pure testable Engine 71v3 adaptive motion fast-copy decision:
// During active full-screen pan/zoom (pan_high_streak >= 2 within 100ms), skip reading the old 26MB DIB
// buffer except every 16th probe frame -> saves 26MB/frame DRAM/L3 read traffic (~0.40ms/frame) while
// auto-returning to exact tile-diff zero_skip / partial-span blitting as soon as panning stops!
inline bool should_use_motion_fast_copy(
    uint32_t pan_high_streak,
    uint32_t motion_fast_seq,
    int64_t  since_prev_present_us
) noexcept {
    if (pan_high_streak < 2u) return false;
    if (since_prev_present_us < 0 || since_prev_present_us > 100000LL) return false;
    // Probe with diff-scan every 16 frames to detect when panning stops!
    return ((motion_fast_seq & 15u) != 0u);
}

// Pure testable Engine 71v4 COMPLEXREGION unclipped-area guard:
// On sparse multi-rect HRGNs (e.g., 114x114 brush cursor unioned with 1x14 ruler tick -> 1.3-1.7 MPx
// bbox with <2% visible pixels), copying 25-30 mostly-clipped tiles into st.bits takes 0.53-1.06ms
// vs stock StretchDIBits 0.12ms. On dense full-viewport blits (e.g., 3061x1786 minus a docked
// palette -> 4.9 MPx visible), Engine 71 stays ~1.9x faster (2.07ms vs stock 4.03ms).
inline bool should_use_e71_for_complex_clip(
    const RECT* clip_rects,
    uint32_t    rect_count,
    const RECT& blit_screen_rc,
    int64_t     bbox_area
) noexcept {
    if (!clip_rects || rect_count == 0u || bbox_area <= 0LL) return true;
    int64_t visible_px = 0;
    for (uint32_t i = 0; i < rect_count; ++i) {
        const int32_t ix0 = (clip_rects[i].left   > blit_screen_rc.left)   ? clip_rects[i].left   : blit_screen_rc.left;
        const int32_t iy0 = (clip_rects[i].top    > blit_screen_rc.top)    ? clip_rects[i].top    : blit_screen_rc.top;
        const int32_t ix1 = (clip_rects[i].right  < blit_screen_rc.right)  ? clip_rects[i].right  : blit_screen_rc.right;
        const int32_t iy1 = (clip_rects[i].bottom < blit_screen_rc.bottom) ? clip_rects[i].bottom : blit_screen_rc.bottom;
        if (ix1 > ix0 && iy1 > iy0) {
            visible_px += static_cast<int64_t>(ix1 - ix0) * static_cast<int64_t>(iy1 - iy0);
        }
    }
    return (visible_px >= 786432LL) && ((visible_px * 2LL) >= bbox_area);
}

struct ScreenBlitMtTimings {
    uint64_t prep_us       = 0;
    uint64_t copy_us       = 0;
    uint64_t bitblt_us     = 0;
    uint64_t content_hash  = 0;
    uint32_t changed_tiles = 0;
    uint32_t total_tiles   = 0;
    uint8_t  present_mode  = 3; // 0=zero_skip, 1=partial_spans, 2=bbox, 3=full
    uint8_t  bypass_reason = 0; // 0=diff_active, 1=epoch_or_geom, 2=dirty_cov, 3=clip_or_child, 4=timeout, 5=not_fg, 6=motion_fast
    uint16_t blt_calls     = 1;
};

class ScreenBlitMtEngine {
public:
    static constexpr int32_t kMaxBands = 12;
    using PreBitBltOverlayFn = void(*)(HDC mem_dc, HWND hwnd, int32_t dst_x0, int32_t dst_y0, int32_t cw, int32_t ch, void* ctx);

    void init(uint8_t* exe_base) noexcept {
        if (!exe_base) return;
        // Zero-RVA inline field getters + CspSymbolTable-resolved TileAcc APIs
        fn_get_w_      = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x60); };
        fn_get_h_      = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x64); };
        fn_get_tile_w_ = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC0); };
        fn_get_tile_h_ = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC4); };
        fn_get_bpc_    = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x9C); };
        fn_acc_ctor_   = g_sym_table.helper_fn<AccCtorFn>("TileAcc::Ctor");
        fn_acc_dtor_   = g_sym_table.helper_fn<AccDtorFn>("TileAcc::Dtor");
        fn_acc_lock_   = g_sym_table.helper_fn<AccLockFn>("TileAcc::LockRect");
        fn_acc_move_   = g_sym_table.helper_fn<AccMoveFn>("TileAcc::Seek");
        fn_acc_rgb_    = +[](void* a) -> uint8_t* { return *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60); };
    }

    template <typename PoolT>
    bool try_blit_mt(
        void*                dc_wrapper,
        const int32_t*       dst_pt,
        void*                offscreen,
        const int32_t*       src_pt,
        const int32_t*       size_wh,
        TlsBlitStage&        st,
        PoolT&               pool,
        uint32_t             max_threads,
        TurboStats&          stats,
        bool                 track,
        bool                 prefer_inline       = false,
        ScreenBlitMtTimings* timings             = nullptr,
        bool                 enable_diff_present = false,
        uint64_t             screen_epoch        = 0,
        bool                 csp_dirty_covers    = false,
        PreBitBltOverlayFn   pre_overlay_fn      = nullptr,
        void*                pre_overlay_ctx     = nullptr
    ) const noexcept {
        LARGE_INTEGER tm_entry{};
        static int64_t s_tm_freq = []() noexcept {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        if (timings) {
            QueryPerformanceCounter(&tm_entry);
        }
        if (!dc_wrapper || !dst_pt || !offscreen || !src_pt || !size_wh ||
            !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ ||
            !fn_get_bpc_ || !fn_acc_ctor_ || !fn_acc_dtor_ || !fn_acc_lock_ ||
            !fn_acc_move_ || !fn_acc_rgb_ ||
            g_in_parallel_for || max_threads <= 1 ||
            !CanvasMtTurboEngine::offscreen_has_no_locks(offscreen)) {
            return false;
        }

        auto* dc_bytes = reinterpret_cast<uint8_t*>(dc_wrapper);
        auto* os_win   = *reinterpret_cast<uint8_t* const*>(dc_bytes + 0x50);
        if (!os_win) return false;
        HWND hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
        HDC  hdc  = *reinterpret_cast<HDC const*>(dc_bytes + 0x08);
        if (!hwnd || !hdc) return false;

        // Exact D2D/layered check @ 0x141B44418: let stock handle layered/D2D windows
        if (((*(os_win + 0xAC) & 0x80u) != 0u) && (*reinterpret_cast<const int32_t*>(dc_bytes) == 1)) {
            return false;
        }

        // Fast 8-bit path only (matches 0x141B4470C..0x141B4471B bpc <= 1)
        if (fn_get_bpc_(offscreen) != 1) return false;

        const int32_t ow = fn_get_w_(offscreen);
        const int32_t oh = fn_get_h_(offscreen);
        const int32_t sx0 = src_pt[0];
        const int32_t sy0 = src_pt[1];
        const int32_t req_w = size_wh[0];
        const int32_t req_h = size_wh[1];
        if (req_w <= 0 || req_h <= 0) return false;

        int32_t cx0 = (sx0 > 0) ? sx0 : 0;
        int32_t cy0 = (sy0 > 0) ? sy0 : 0;
        int32_t cx1 = (sx0 + req_w < ow) ? (sx0 + req_w) : ow;
        int32_t cy1 = (sy0 + req_h < oh) ? (sy0 + req_h) : oh;
        int32_t cw  = cx1 - cx0;
        int32_t ch  = cy1 - cy0;
        if (cw <= 0 || ch <= 0) return false;

        const int32_t tile_w = fn_get_tile_w_(offscreen);
        const int32_t tile_h = fn_get_tile_h_(offscreen);
        const int64_t orig_area = static_cast<int64_t>(cw) * static_cast<int64_t>(ch);
        if (tile_w < 64 || tile_h < 64 || orig_area < 262144LL) {
            return false;
        }

        int32_t dst_x0 = dst_pt[0] + (cx0 - sx0);
        int32_t dst_y0 = dst_pt[1] + (cy0 - sy0);
        int32_t dst_x1 = dst_x0 + cw;
        int32_t dst_y1 = dst_y0 + ch;

        // Engine 17v6 (v3.5.4): Apply child-window ExcludeClipRect FIRST, then intersect
        // with GetClipBox(hdc) BEFORE copying tiles or calling NtGdiBitBlt!
        // Any pixels clipped out by WM_PAINT rcPaint, docked palettes, or child windows
        // are NEVER copied into st.bits AND NEVER blitted through win32k!
        const uint64_t child_cnt = *reinterpret_cast<const uint64_t*>(os_win + 0x9C0);
        const int32_t  clip_flag = *reinterpret_cast<const int32_t*>(os_win + 0x198);
        int saved_dc = 0;
        uint64_t child_clip_hash = 14695981039346656037ULL;
        if (child_cnt > 0 && clip_flag != 0) {
            const auto* head = *reinterpret_cast<const OsWinChildMapNode* const*>(os_win + 0x9B8);
            if (head && head->left && head->left != head) {
                saved_dc = SaveDC(hdc);
                const OsWinChildMapNode* node = head->left;
                const uint64_t max_steps = (child_cnt < 4096ULL) ? (child_cnt + 16ULL) : 4096ULL;
                for (uint64_t step = 0; step < max_steps && node && node != head && node->is_nil == 0; ++step) {
                    if (node->skip_flag == 0) {
                        HWND child = GetDlgItem(hwnd, node->child_id);
                        if (child && IsWindowVisible(child)) {
                            RECT rc{};
                            if (GetWindowRect(child, &rc)) {
                                POINT pt0{ rc.left, rc.top };
                                POINT pt1{ rc.right, rc.bottom };
                                ScreenToClient(hwnd, &pt0);
                                ScreenToClient(hwnd, &pt1);
                                if (pt0.x < dst_x1 && pt1.x > dst_x0 && pt0.y < dst_y1 && pt1.y > dst_y0) {
                                    ExcludeClipRect(hdc, pt0.x, pt0.y, pt1.x, pt1.y);
                                    child_clip_hash ^= static_cast<uint64_t>(static_cast<uint32_t>(pt0.x))
                                                    | (static_cast<uint64_t>(static_cast<uint32_t>(pt0.y)) << 32);
                                    child_clip_hash *= 1099511628211ULL;
                                    child_clip_hash ^= static_cast<uint64_t>(static_cast<uint32_t>(pt1.x))
                                                    | (static_cast<uint64_t>(static_cast<uint32_t>(pt1.y)) << 32);
                                    child_clip_hash *= 1099511628211ULL;
                                }
                            }
                        }
                    }
                    // Exact MSVC std::map RB-tree in-order successor
                    if (node->right && node->right->is_nil == 0) {
                        node = node->right;
                        while (node->left && node->left->is_nil == 0) node = node->left;
                    } else {
                        const OsWinChildMapNode* par = node->parent;
                        while (par && par->is_nil == 0 && node == par->right) {
                            node = par;
                            par  = par->parent;
                        }
                        node = par;
                    }
                }
            }
        }

        auto restore_if_saved = [&]() noexcept {
            if (saved_dc != 0) {
                RestoreDC(hdc, saved_dc);
                saved_dc = 0;
            }
        };

        // Tighten blit & copy rect to hdc's exact visible clip bounding box (100% pixel-identical!)
        bool clip_is_valid = false;
        int  clip_type     = ERROR;
        RECT cur_clip_rc{};
        if (GetMapMode(hdc) == MM_TEXT) {
            POINT wo{}, vo{};
            if (GetWindowOrgEx(hdc, &wo) && GetViewportOrgEx(hdc, &vo) &&
                wo.x == 0 && wo.y == 0 && vo.x == 0 && vo.y == 0) {
                RECT clip_rc{};
                clip_type = GetClipBox(hdc, &clip_rc);
                if (clip_type == SIMPLEREGION || clip_type == COMPLEXREGION) {
                    clip_is_valid = true;
                    cur_clip_rc   = clip_rc;
                }
                if (clip_type == NULLREGION) {
                    restore_if_saved();
                    *reinterpret_cast<int32_t*>(os_win + 0x198) = 1;
                    if (track) {
                        stats.screen_blit_clip_empty_skips.fetch_add(1, std::memory_order_relaxed);
                        stats.screen_blit_clip_saved_px.fetch_add(static_cast<uint64_t>(orig_area), std::memory_order_relaxed);
                    }
                    return true;
                }
                if (clip_type == SIMPLEREGION || clip_type == COMPLEXREGION) {
                    const int32_t nx0 = (dst_x0 > clip_rc.left)   ? dst_x0 : clip_rc.left;
                    const int32_t ny0 = (dst_y0 > clip_rc.top)    ? dst_y0 : clip_rc.top;
                    const int32_t nx1 = (dst_x1 < clip_rc.right)  ? dst_x1 : clip_rc.right;
                    const int32_t ny1 = (dst_y1 < clip_rc.bottom) ? dst_y1 : clip_rc.bottom;
                    if (nx1 <= nx0 || ny1 <= ny0) {
                        restore_if_saved();
                        *reinterpret_cast<int32_t*>(os_win + 0x198) = 1;
                        if (track) {
                            stats.screen_blit_clip_empty_skips.fetch_add(1, std::memory_order_relaxed);
                            stats.screen_blit_clip_saved_px.fetch_add(static_cast<uint64_t>(orig_area), std::memory_order_relaxed);
                        }
                        return true;
                    }
                    cx0 += (nx0 - dst_x0);
                    cy0 += (ny0 - dst_y0);
                    cx1 -= (dst_x1 - nx1);
                    cy1 -= (dst_y1 - ny1);
                    dst_x0 = nx0;
                    dst_y0 = ny0;
                    dst_x1 = nx1;
                    dst_y1 = ny1;
                    cw = cx1 - cx0;
                    ch = cy1 - cy0;
                }
            }
        }

        const int64_t area = static_cast<int64_t>(cw) * static_cast<int64_t>(ch);
        if (cw <= 0 || ch <= 0) {
            restore_if_saved();
            *reinterpret_cast<int32_t*>(os_win + 0x198) = 1;
            return true;
        }
        if (track && orig_area > area) {
            stats.screen_blit_clip_saved_px.fetch_add(static_cast<uint64_t>(orig_area - area), std::memory_order_relaxed);
        }

        // v3.8.6 FIX: Guard against sparse COMPLEXREGION HRGNs (brush cursor + ruler tick union).
        if (!st.vsync_playback && clip_type == COMPLEXREGION) {
            if (!st.sys_rgn) st.sys_rgn = CreateRectRgn(0, 0, 0, 0);
            POINT dc_org{};
            if (st.sys_rgn && GetRandomRgn(hdc, st.sys_rgn, SYSRGN) == 1 && GetDCOrgEx(hdc, &dc_org)) {
                alignas(8) uint8_t rgn_buf[sizeof(RGNDATAHEADER) + 32u * sizeof(RECT)];
                const DWORD rbytes = GetRegionData(st.sys_rgn, sizeof(rgn_buf), reinterpret_cast<RGNDATA*>(rgn_buf));
                if (rbytes >= sizeof(RGNDATAHEADER)) {
                    const auto* rd = reinterpret_cast<const RGNDATA*>(rgn_buf);
                    const auto* rects = reinterpret_cast<const RECT*>(rd->Buffer);
                    const RECT blit_screen_rc{
                        dc_org.x + dst_x0, dc_org.y + dst_y0,
                        dc_org.x + dst_x1, dc_org.y + dst_y1
                    };
                    if (!should_use_e71_for_complex_clip(rects, rd->rdh.nCount, blit_screen_rc, area)) {
                        restore_if_saved();
                        return false;
                    }
                }
            }
        }

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        // v3.7.27: Decide inline vs MT BEFORE splitting bands! For <1 MPx (or <2 MPx during active
        // brush strokes), use ONE single band (nb = 1) so inline copy acquires TileAcc::LockRect
        // ONCE instead of 8 times on the UI thread!
        const int64_t mt_min_area = prefer_inline ? 2097152LL : 1048576LL;
        int32_t nb = 1;
        if (area < mt_min_area || max_threads <= 1) {
            by0[0] = cy0;
            by1[0] = cy1;
        } else {
            // v3.7.7: Match physical core count (e.g. 8 bands on 8-core Ryzen 7 7800X3D) so 1920px
            // (8x256px tile rows) splits evenly into 1 tile row per physical core (zero 2x load imbalance!).
            const uint32_t phys_cap = std::min<uint32_t>(detect_physical_core_count(), static_cast<uint32_t>(kMaxBands));
            const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, phys_cap));
            nb = split_tile_aligned_bands(cy0, cy1, tile_h, req_bands, by0, by1);
            if (nb < 1) {
                restore_if_saved();
                return false;
            }
        }

        if (!st.ensure(hdc, cw, ch)) {
            restore_if_saved();
            return false;
        }

        const int32_t tx_base = cx0 / tile_w;
        const int32_t ty_base = cy0 / tile_h;
        const int32_t grid_w  = ((cx1 - 1) / tile_w) - tx_base + 1;
        const int32_t grid_h  = ((cy1 - 1) / tile_h) - ty_base + 1;
        const bool    grid_fits = (grid_w > 0 && grid_h > 0 && (grid_w * grid_h) <= 384);
        const bool    same_stage_geom =
            (st.last_present_hwnd == hwnd && st.last_present_hwnd != nullptr &&
             dst_x0 == st.last_dst_x0 && dst_y0 == st.last_dst_y0 &&
             cw == st.last_cw && ch == st.last_ch);
        const bool    want_nt = should_use_nt_stream_for_frame(static_cast<size_t>(area) * 4ULL, detect_l3_cache_bytes());
        int64_t since_prev_us = -1;
        if (tm_entry.QuadPart > 0 && st.last_present_qpc > 0 && tm_entry.QuadPart >= st.last_present_qpc) {
            since_prev_us = ((tm_entry.QuadPart - st.last_present_qpc) * 1000000LL) / s_tm_freq;
        }
        const bool    eff_diff    = enable_diff_present && (pre_overlay_fn == nullptr);
        const bool    motion_fast = eff_diff && !st.vsync_playback && same_stage_geom &&
                                    should_use_motion_fast_copy(st.pan_high_streak, st.motion_fast_seq + 1u, since_prev_us);
        const bool    do_diff_scan = eff_diff && !st.vsync_playback && same_stage_geom && grid_fits && !want_nt && !motion_fast;

        uint8_t bypass_reason = 0;
        bool can_diff_present = false;
        if (motion_fast) {
            bypass_reason = 6;
            ++st.motion_fast_seq;
        } else if (do_diff_scan) {
            if (screen_epoch == 0 || screen_epoch != st.last_present_epoch) {
                bypass_reason = 1;
            } else if (!csp_dirty_covers) {
                bypass_reason = 2;
            } else if (!clip_is_valid || !st.last_clip_valid ||
                       clip_type != SIMPLEREGION ||
                       !EqualRect(&cur_clip_rc, &st.last_clip_rc) ||
                       child_clip_hash != st.last_child_clip_hash) {
                if (clip_type == COMPLEXREGION) {
                    complex_clip_bypasses_.fetch_add(1ULL, std::memory_order_relaxed);
                }
                bypass_reason = 3;
            } else if (GetForegroundWindow() != hwnd) {
                bypass_reason = 5;
            } else if (tm_entry.QuadPart == 0 || st.last_full_sync_qpc == 0 ||
                       (tm_entry.QuadPart - st.last_full_sync_qpc) > (s_tm_freq / 4LL)) {
                bypass_reason = 4;
            } else {
                can_diff_present = true;
            }
        } else if (eff_diff) {
            bypass_reason = 1;
        }

        struct BlitMtCtx {
            AccCtorFn      fn_ctor;
            AccDtorFn      fn_dtor;
            AccLockFn      fn_lock;
            AccMoveFn      fn_move;
            AccRgbFn       fn_rgb;
            void*          offscreen;
            uint32_t*      dst_bits;
            int32_t        dst_cap_w;
            int32_t        cx0, cy0, cx1;
            int32_t        tile_w, tile_h;
            int32_t        tx_base, ty_base, grid_w;
            const int32_t* by0;
            const int32_t* by1;
            bool           want_nt_stream;
            bool           do_diff_scan;
            std::atomic<int32_t>  abort_flag{0};
            std::atomic<int32_t>  did_nt_stream{0};
            std::atomic<uint64_t> tiles_copied{0};
            std::atomic<uint64_t> dirty_bits[6]{};
            std::atomic<uint32_t> changed_tiles{0};
        } ctx{
            fn_acc_ctor_, fn_acc_dtor_, fn_acc_lock_, fn_acc_move_, fn_acc_rgb_,
            offscreen, st.bits, st.cap_w, cx0, cy0, cx1, tile_w, tile_h, tx_base, ty_base, grid_w, by0, by1,
            want_nt, do_diff_scan
        };

        auto copy_band = [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<BlitMtCtx*>(p);
            if (c->abort_flag.load(std::memory_order_relaxed) != 0) return;

            const int32_t band_y0 = c->by0[idx];
            const int32_t band_y1 = c->by1[idx];
            const int32_t lock_rc[4] = { c->cx0, band_y0, c->cx1, band_y1 };

            alignas(16) uint8_t acc[kTileAccBufBytes]{};
            c->fn_ctor(acc, c->offscreen);
            if (c->fn_lock(acc, 0, lock_rc) == 0) {
                c->abort_flag.store(1, std::memory_order_relaxed);
                c->fn_dtor(acc);
                return;
            }

            const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
            const int32_t tx_first = c->cx0 / c->tile_w;
            const int32_t tx_last  = (c->cx1 - 1) / c->tile_w;
            const int32_t ty_first = band_y0 / c->tile_h;
            const int32_t ty_last  = (band_y1 - 1) / c->tile_h;

            bool     local_nt      = false;
            uint64_t local_tiles   = 0;
            uint64_t local_bits[6]{};
            uint32_t local_changed = 0;

            for (int32_t ty = ty_first; ty <= ty_last; ++ty) {
                const int32_t tile_y0 = ty * c->tile_h;
                const int32_t iy0 = (tile_y0 > band_y0) ? tile_y0 : band_y0;
                const int32_t iy1 = (tile_y0 + c->tile_h < band_y1) ? (tile_y0 + c->tile_h) : band_y1;
                const int32_t h   = iy1 - iy0;
                if (h <= 0) continue;

                for (int32_t tx = tx_first; tx <= tx_last; ++tx) {
                    const int32_t tile_x0 = tx * c->tile_w;
                    const int32_t ix0 = (tile_x0 > c->cx0) ? tile_x0 : c->cx0;
                    const int32_t ix1 = (tile_x0 + c->tile_w < c->cx1) ? (tile_x0 + c->tile_w) : c->cx1;
                    const int32_t w   = ix1 - ix0;
                    if (w <= 0) continue;

                    if (c->fn_move(acc, ix0, iy0) == 0) {
                        c->abort_flag.store(1, std::memory_order_relaxed);
                        c->fn_dtor(acc);
                        return;
                    }
                    const uint8_t* rgb = c->fn_rgb(acc);
                    if (!rgb || cur->rgb_bpp != 4 || cur->rgb_stride < w * 4) {
                        c->abort_flag.store(1, std::memory_order_relaxed);
                        c->fn_dtor(acc);
                        return;
                    }

                    uint32_t* dst = c->dst_bits
                                  + static_cast<int64_t>(iy0 - c->cy0) * c->dst_cap_w
                                  + (ix0 - c->cx0);
                    if (c->do_diff_scan) {
                        if (copy_bgrx_tile_rows_diff_avx2(rgb, cur->rgb_stride, dst, c->dst_cap_w, w, h)) {
                            const uint32_t bit = static_cast<uint32_t>((ty - c->ty_base) * c->grid_w + (tx - c->tx_base));
                            if (bit < 384u) {
                                local_bits[bit >> 6] |= (1ULL << (bit & 63u));
                            }
                            ++local_changed;
                        }
                    } else if (copy_bgrx_tile_rows_avx2(rgb, cur->rgb_stride, dst, c->dst_cap_w, w, h, c->want_nt_stream)) {
                        local_nt = true;
                    }
                    ++local_tiles;
                }
            }

            c->fn_dtor(acc);
            if (local_nt) {
                c->did_nt_stream.store(1, std::memory_order_relaxed);
            }
            if (local_changed > 0) {
                for (int k = 0; k < 6; ++k) {
                    if (local_bits[k] != 0ULL) {
                        c->dirty_bits[k].fetch_or(local_bits[k], std::memory_order_relaxed);
                    }
                }
                c->changed_tiles.fetch_add(local_changed, std::memory_order_relaxed);
            }
            c->tiles_copied.fetch_add(local_tiles, std::memory_order_relaxed);
        };

        LARGE_INTEGER tm_copy0{}, tm_copy1{}, tm_blt1{};
        if (timings) QueryPerformanceCounter(&tm_copy0);

        if (nb == 1 || area < mt_min_area) {
            for (int32_t i = 0; i < nb; ++i) copy_band(&ctx, i);
        } else {
            pool.dispatch(nb, copy_band, &ctx, max_threads);
        }

        if (ctx.abort_flag.load(std::memory_order_acquire) != 0) {
            restore_if_saved();
            return false;
        }
        if (ctx.did_nt_stream.load(std::memory_order_acquire) != 0) {
            _mm_sfence();
        }
        if (timings) {
            QueryPerformanceCounter(&tm_copy1);
            // 32-point L3-hot FNV-1a content hash (~15 ns) for compatibility with v3737 telemetry
            uint64_t h = 14695981039346656037ULL;
            if (st.bits && cw > 0 && ch > 0) {
                for (int32_t ry = 0; ry < 4; ++ry) {
                    const int32_t y = (ch * (ry * 2 + 1)) / 8;
                    const uint32_t* row = st.bits + static_cast<int64_t>(y) * st.cap_w;
                    for (int32_t rx = 0; rx < 8; ++rx) {
                        const int32_t x = (cw * (rx * 2 + 1)) / 16;
                        h ^= static_cast<uint64_t>(row[x] & 0x00FFFFFFu);
                        h *= 1099511628211ULL;
                    }
                }
            }
            timings->content_hash  = h;
            timings->total_tiles   = static_cast<uint32_t>(ctx.tiles_copied.load(std::memory_order_relaxed));
            timings->changed_tiles = do_diff_scan ? ctx.changed_tiles.load(std::memory_order_relaxed) : timings->total_tiles;
            timings->bypass_reason = bypass_reason;
        }

        // Preserve stock side-effect @ 0x141B4463E
        *reinterpret_cast<int32_t*>(os_win + 0x198) = 1;

        const bool did_vsync = st.maybe_dwm_vsync(area, stats, track);
        uint8_t  present_mode = 3;
        uint16_t blt_calls    = 1;
        bool     did_full_sync = false;

        if (can_diff_present) {
            uint64_t dbits[6]{};
            for (int k = 0; k < 6; ++k) dbits[k] = ctx.dirty_bits[k].load(std::memory_order_relaxed);
            const DirtyTileSpanPlan plan = build_dirty_tile_span_plan(
                dbits, grid_w, grid_h, tx_base, ty_base, cx0, cy0, cw, ch, tile_w, tile_h);
            present_mode = plan.mode;
            if (plan.mode == 0) {
                // 0 pixels changed across entire viewport -> SKIP NtGdiBitBlt completely (0.00 ms + zero DWM lock)!
                blt_calls = 0;
            } else if (plan.mode == 1) {
                blt_calls = static_cast<uint16_t>(plan.span_count);
                for (uint32_t si = 0; si < plan.span_count; ++si) {
                    const auto& sp = plan.spans[si];
                    BitBlt(hdc, dst_x0 + sp.x0, dst_y0 + sp.y0,
                           sp.x1 - sp.x0, sp.y1 - sp.y0,
                           st.mem_dc, sp.x0, sp.y0, SRCCOPY);
                }
            } else if (plan.mode == 2) {
                blt_calls = 1;
                BitBlt(hdc, dst_x0 + plan.bbox.x0, dst_y0 + plan.bbox.y0,
                       plan.bbox.x1 - plan.bbox.x0, plan.bbox.y1 - plan.bbox.y0,
                       st.mem_dc, plan.bbox.x0, plan.bbox.y0, SRCCOPY);
            } else {
                blt_calls = 1;
                BitBlt(hdc, dst_x0, dst_y0, cw, ch, st.mem_dc, 0, 0, SRCCOPY);
                did_full_sync = true;
            }
        } else {
            if (pre_overlay_fn) {
                POINT old_org{};
                SetViewportOrgEx(st.mem_dc, -dst_x0, -dst_y0, &old_org);
                pre_overlay_fn(st.mem_dc, hwnd, dst_x0, dst_y0, cw, ch, pre_overlay_ctx);
                SetViewportOrgEx(st.mem_dc, old_org.x, old_org.y, nullptr);
            }
            BitBlt(hdc, dst_x0, dst_y0, cw, ch, st.mem_dc, 0, 0, SRCCOPY);
            did_full_sync = true;
        }

        restore_if_saved();
        if (did_vsync || (st.vsync_playback && area >= static_cast<int64_t>(st.vsync_min_px))) {
            GdiFlush();
        }
        if (timings) {
            QueryPerformanceCounter(&tm_blt1);
            timings->prep_us      = (tm_copy0.QuadPart > tm_entry.QuadPart) ? static_cast<uint64_t>(((tm_copy0.QuadPart - tm_entry.QuadPart) * 1000000LL) / s_tm_freq) : 0ULL;
            timings->copy_us      = (tm_copy1.QuadPart > tm_copy0.QuadPart) ? static_cast<uint64_t>(((tm_copy1.QuadPart - tm_copy0.QuadPart) * 1000000LL) / s_tm_freq) : 0ULL;
            timings->bitblt_us    = (tm_blt1.QuadPart  > tm_copy1.QuadPart) ? static_cast<uint64_t>(((tm_blt1.QuadPart  - tm_copy1.QuadPart) * 1000000LL) / s_tm_freq) : 0ULL;
            timings->present_mode = present_mode;
            timings->blt_calls    = blt_calls;
        }
        // Update persistent screen-sync metadata (periodic 250ms full sync keeps screen self-healed!)
        if (!st.vsync_playback && !want_nt) {
            st.last_present_hwnd    = hwnd;
            st.last_dst_x0          = dst_x0;
            st.last_dst_y0          = dst_y0;
            st.last_cw              = cw;
            st.last_ch              = ch;
            st.last_present_epoch   = pre_overlay_fn ? 0ULL : screen_epoch;
            st.last_clip_valid      = clip_is_valid;
            st.last_clip_rc         = cur_clip_rc;
            st.last_child_clip_hash = child_clip_hash;
            int64_t end_qpc = (tm_blt1.QuadPart > 0) ? tm_blt1.QuadPart : tm_entry.QuadPart;
            if (end_qpc == 0) {
                LARGE_INTEGER li{}; QueryPerformanceCounter(&li);
                end_qpc = li.QuadPart;
            }
            st.last_present_qpc = end_qpc;
            if (did_full_sync) {
                st.last_full_sync_qpc = end_qpc;
            }
            if (do_diff_scan) {
                const uint32_t tot_t = static_cast<uint32_t>(ctx.tiles_copied.load(std::memory_order_relaxed));
                const uint32_t chg_t = ctx.changed_tiles.load(std::memory_order_relaxed);
                if (tot_t > 0 && chg_t * 5u >= tot_t * 2u) {
                    if (st.pan_high_streak < 16u) ++st.pan_high_streak;
                    st.motion_fast_seq = 0u;
                } else {
                    st.pan_high_streak = 0u;
                    st.motion_fast_seq = 0u;
                }
            } else if (!motion_fast) {
                st.pan_high_streak = 0u;
                st.motion_fast_seq = 0u;
            }
        }

        if (track) {
            stats.screen_blit_mt_batches.fetch_add(1, std::memory_order_relaxed);
            stats.screen_blit_batches.fetch_add(1, std::memory_order_relaxed);
            stats.screen_blit_tiles_batched.fetch_add(ctx.tiles_copied.load(std::memory_order_relaxed), std::memory_order_relaxed);
            stats.screen_blit_bitblts.fetch_add(blt_calls, std::memory_order_relaxed);
        }
        return true;
    }

    static inline bool can_diff_scan_for_clip_type(int clip_type) noexcept {
        return clip_type == SIMPLEREGION;
    }
    uint64_t complex_clip_bypasses() const noexcept {
        return complex_clip_bypasses_.load(std::memory_order_relaxed);
    }

    // Zero-allocation SEH 4x4 interior pixel probe (<5 us) on a PWOffscreen using already-bound TileAcc helpers.
    bool sample_16_seh(
        void*    offscreen,
        int32_t  x0,
        int32_t  y0,
        int32_t  w,
        int32_t  h,
        uint32_t out_bgra[16]
    ) const noexcept {
        if (!offscreen || !out_bgra || w <= 0 || h <= 0) return false;
        if (!fn_get_w_ || !fn_get_h_ || !fn_get_bpc_ || !fn_acc_ctor_ || !fn_acc_dtor_ ||
            !fn_acc_lock_ || !fn_acc_move_ || !fn_acc_rgb_) {
            return false;
        }
        alignas(16) uint8_t acc[kTileAccBufBytes]{};
        bool acc_live = false;
        __try {
            const int32_t ow = fn_get_w_(offscreen);
            const int32_t oh = fn_get_h_(offscreen);
            if (ow <= 0 || oh <= 0 || fn_get_bpc_(offscreen) != 1) return false;
            int32_t cx0 = (x0 > 0) ? x0 : 0;
            int32_t cy0 = (y0 > 0) ? y0 : 0;
            int32_t cx1 = (x0 + w < ow) ? (x0 + w) : ow;
            int32_t cy1 = (y0 + h < oh) ? (y0 + h) : oh;
            if (cx1 <= cx0 || cy1 <= cy0) return false;
            fn_acc_ctor_(acc, offscreen);
            acc_live = true;
            const int32_t lrc[4]{ cx0, cy0, cx1, cy1 };
            if (fn_acc_lock_(acc, 0, lrc) == 0) {
                acc_live = false;
                fn_acc_dtor_(acc);
                return false;
            }
            const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
            bool ok = true;
            int idx = 0;
            for (int r = 0; r < 4 && ok; ++r) {
                int32_t py = y0 + static_cast<int32_t>((static_cast<int64_t>(h) * (2 * r + 1)) / 8);
                if (py < cy0) py = cy0;
                if (py >= cy1) py = cy1 - 1;
                for (int c = 0; c < 4 && ok; ++c) {
                    int32_t px = x0 + static_cast<int32_t>((static_cast<int64_t>(w) * (2 * c + 1)) / 8);
                    if (px < cx0) px = cx0;
                    if (px >= cx1) px = cx1 - 1;
                    if (fn_acc_move_(acc, px, py) == 0) {
                        ok = false;
                        break;
                    }
                    const uint8_t* rgb = fn_acc_rgb_(acc);
                    if (!rgb || cur->rgb_bpp != 4) {
                        ok = false;
                        break;
                    }
                    uint32_t px_val = 0u;
                    std::memcpy(&px_val, rgb, 4u);
                    out_bgra[idx++] = px_val;
                }
            }
            acc_live = false;
            fn_acc_dtor_(acc);
            return ok && idx == 16;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (acc_live) {
                destroy_acc_seh(acc);
                probe_seh_dtor_cleanups_.fetch_add(1ULL, std::memory_order_relaxed);
            }
            return false;
        }
    }

    uint64_t probe_seh_dtor_cleanups() const noexcept {
        return probe_seh_dtor_cleanups_.load(std::memory_order_relaxed);
    }

    void debug_bind_probe_accessors_for_test(
        int32_t(__fastcall* fw)(void*), int32_t(__fastcall* fh)(void*), int32_t(__fastcall* fbpc)(void*),
        void(__fastcall* fctor)(void*, void*), void(__fastcall* fdtor)(void*),
        int32_t(__fastcall* flock)(void*, int32_t, const int32_t*),
        int32_t(__fastcall* fmove)(void*, int32_t, int32_t),
        uint8_t*(__fastcall* frgb)(void*)
    ) noexcept {
        fn_get_w_    = fw;
        fn_get_h_    = fh;
        fn_get_bpc_  = fbpc;
        fn_acc_ctor_ = fctor;
        fn_acc_dtor_ = fdtor;
        fn_acc_lock_ = flock;
        fn_acc_move_ = fmove;
        fn_acc_rgb_  = frgb;
    }

    static constexpr size_t kTileAccBufBytes = 0x180u;
    static_assert(kTileAccBufBytes >= 0x180u, "CSP TileAcc requires >= 0x180 bytes on stack");

private:
    void destroy_acc_seh(void* acc) const noexcept {
        __try {
            if (fn_acc_dtor_) fn_acc_dtor_(acc);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    mutable std::atomic<uint64_t> complex_clip_bypasses_{0};
    mutable std::atomic<uint64_t> probe_seh_dtor_cleanups_{0};
    using OffIntFn  = int32_t(__fastcall*)(void* offscreen);
    using AccCtorFn = void(__fastcall*)(void* acc, void* offscreen);
    using AccDtorFn = void(__fastcall*)(void* acc);
    using AccLockFn = int32_t(__fastcall*)(void* acc, int32_t write_mode, const int32_t* rect);
    using AccMoveFn = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);
    using AccRgbFn  = uint8_t*(__fastcall*)(void* acc);

public:
    void bind_test_fns(
        OffIntFn  get_w,
        OffIntFn  get_h,
        OffIntFn  get_bpc,
        AccCtorFn acc_ctor,
        AccDtorFn acc_dtor,
        AccLockFn acc_lock,
        AccMoveFn acc_move,
        AccRgbFn  acc_rgb
    ) noexcept {
        fn_get_w_    = get_w;
        fn_get_h_    = get_h;
        fn_get_bpc_  = get_bpc;
        fn_acc_ctor_ = acc_ctor;
        fn_acc_dtor_ = acc_dtor;
        fn_acc_lock_ = acc_lock;
        fn_acc_move_ = acc_move;
        fn_acc_rgb_  = acc_rgb;
    }

private:

    OffIntFn  fn_get_w_      = nullptr;
    OffIntFn  fn_get_h_      = nullptr;
    OffIntFn  fn_get_tile_w_ = nullptr;
    OffIntFn  fn_get_tile_h_ = nullptr;
    OffIntFn  fn_get_bpc_    = nullptr;
    AccCtorFn fn_acc_ctor_   = nullptr;
    AccDtorFn fn_acc_dtor_   = nullptr;
    AccLockFn fn_acc_lock_   = nullptr;
    AccMoveFn fn_acc_move_   = nullptr;
    AccRgbFn  fn_acc_rgb_    = nullptr;
};

} // namespace csp_turbo
