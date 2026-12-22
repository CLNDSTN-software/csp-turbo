#pragma once

// ============================================================================
// ENGINE 82 (Experimental): Full GPU Playback Renderer — CSP Boundary & Facade
//
// Bridges Clip Studio Paint's live CanvasViewRenderer / PWCanvasModel / PWLayer
// scene graph + sparse PWOffscreenMipmap tile storage to the pure GPU playback
// engine (`gpu_playback/gp_engine.hpp`) and canvas-scoped DirectComposition
// presenter lease (`d3d11_flip_presenter.hpp`).
// ============================================================================

#include "composite_tile_cache.hpp"
#include "crash_shield.hpp"
#include "csp_symbol_table.hpp"
#include "d3d11_flip_presenter.hpp"
#include "gpu_bicubic_resample.hpp"
#include "gpu_health.hpp"
#include "gpu_vram_exempt.hpp"
#include "gpu_playback/gp_csp_sandbox.hpp"
#include "gpu_playback/gp_canon3d.hpp"
#include "gpu_playback/gp_mat_ahead.hpp"
#include "gpu_playback/gp_engine.hpp"
#include "gpu_playback/gp_selftest.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

namespace csp_turbo {

// Pure unit-testable auto VRAM budget helper for Engine 82:
// Because WDDM backs every D3D11_USAGE_DEFAULT texture in GetProcessMemoryInfo().PrivateUsage,
// auto mode (`cfg_mb <= 0`) caps Engine 82's VRAM budget against CSP's live SwapManager MemCheck
// headroom so GPU playback does not push CSP into SWP_0 disk swap thrashing on tighter memory settings.
// Pure main-view recognition helper (PR #91): isolates floating Sub Views / Navigator from the main
// canvas backing offscreen. When win_off is null, returns false (caller logs fail=104 rather than
// misclassifying the main canvas as a secondary sub-view).
inline bool is_e82_main_view(
    int32_t     widget_w,
    int32_t     widget_h,
    const void* dc_tgt_off,
    const void* win_off
) noexcept {
    return (widget_w >= 400 && widget_h >= 300) &&
           (dc_tgt_off != nullptr) &&
           (win_off != nullptr && dc_tgt_off == win_off);
}

// Pure SkipSecondary guard: only skip genuine Navigator/secondary sub-view paints of the active
// document. NEVER skip when win_off is missing or when `self` is the latched main canvas renderer
// (e.g., during a window resize backing-offscreen swap), which would freeze the main canvas.
inline bool should_e82_skip_secondary(
    bool        snap_ok,
    bool        is_main_view,
    bool        is_playing_or_armed,
    uint64_t    doc_id,
    uint64_t    session_doc_id,
    const void* win_off,
    const void* self,
    const void* last_main_renderer
) noexcept {
    if (!snap_ok || is_main_view) return false;
    if (!is_playing_or_armed || doc_id == 0ULL || doc_id != session_doc_id) return false;
    if (win_off == nullptr) return false;
    if (self != nullptr && self == last_main_renderer) return false;
    return true;
}

// Pick the single monitor with the largest pixel area instead of combining independent max(w) and
// max(h) across landscape + portrait monitors (which would inflate FrameWindow to 8192x8192 = 341 MB).
inline void pick_largest_monitor_area_px(
    const int32_t* ws,
    const int32_t* hs,
    size_t         count,
    int32_t&       out_w,
    int32_t&       out_h
) noexcept {
    int64_t best_area = 0;
    int32_t bw = 0, bh = 0;
    for (size_t i = 0; i < count; ++i) {
        const int32_t w = ws[i];
        const int32_t h = hs[i];
        if (w <= 0 || h <= 0) continue;
        const int64_t area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
        if (area > best_area) {
            best_area = area;
            bw = w;
            bh = h;
        }
    }
    out_w = bw;
    out_h = bh;
}

inline uint64_t compute_e82_auto_vram_budget(
    int32_t  cfg_mb,
    uint64_t dedicated_vram_bytes,
    uint64_t csp_mem_limit_bytes,
    uint64_t non_e82_priv_bytes,
    uint64_t external_vram_bytes = 0ULL
) noexcept {
    if (cfg_mb > 0) {
        return static_cast<uint64_t>(std::clamp<int32_t>(cfg_mb, 256, 8192)) << 20;
    }
    uint64_t base = (dedicated_vram_bytes > 0ULL)
        ? std::clamp<uint64_t>(dedicated_vram_bytes / 2ULL, 1024ULL << 20, 2048ULL << 20)
        : (1024ULL << 20);
    if (csp_mem_limit_bytes >= (512ULL << 20)) {
        constexpr uint64_t kReserve  = 768ULL << 20;
        constexpr uint64_t kMinAuto  = 512ULL << 20;
        // Overflow-safe (no wrap for any 64-bit input): non_e82 + kReserve and avail * 3 must never wrap into a
        // larger budget than CSP's own commit allows.
        const uint64_t avail = (non_e82_priv_bytes < csp_mem_limit_bytes && csp_mem_limit_bytes - non_e82_priv_bytes > kReserve)
            ? (csp_mem_limit_bytes - non_e82_priv_bytes - kReserve) : 0ULL;
        // Account for ~25% WDDM commit + driver overhead above raw texture bytes (exact floor(avail * 3 / 4))
        const uint64_t safe_vram = (avail / 4ULL) * 3ULL + ((avail % 4ULL) * 3ULL) / 4ULL;
        // External VRAM (presenter swapchain/mirror + Engine 83 GPU Timeline) is already
        // subtracted inside plan_vram_reservations(); include it in the minimum auto floor so
        // presenter/E83 growth never starves E82's PagePool arena headroom below ~450 MB on
        // large monitors under memory pressure (prevents pool_exh/memo_exh upload thrashing).
        const uint64_t floor_raw = (external_vram_bytes > UINT64_MAX - kMinAuto) ? UINT64_MAX : (kMinAuto + external_vram_bytes);
        const uint64_t min_floor = std::min<uint64_t>(base, floor_raw);
        const uint64_t capped = std::max<uint64_t>(min_floor, safe_vram);
        if (capped < base) base = capped;
    }
    return base;
}

// GPU-sized auto VRAM budget (Engine 82). Inputs beyond the legacy helper: the bound adapter's DXGI LOCAL budget
// (IDXGIAdapter3::QueryVideoMemoryInfo; 0 = unavailable -> dedicated_vram_bytes), free / total physical RAM, and
// whether the QuerySystemAndProcessMemory dedicated-VRAM exemption hook is live.
//   * Hook active (auto): min(gpu_local_budget * 40%, 3072 MB), clamped by avail_phys * 35% (a low-RAM PC never
//     pages), floored at 512 MB (+ external presenter / E83 VRAM when the GPU share allows it).
//   * Hook inactive (fallback / headless): the legacy csp_mem_limit clamp, slab-aware with a ceiling of up to
//     3072 MB when CSP's commit headroom allows it (the base still follows dedicated / 2).
//   * Never more than the adapter has free for this engine (gpu_free_bytes), not even for the 512 MB floor.
//   * Integrated graphics (unified_memory): min(15% of free RAM, 40% of the GPU budget, 768 MB) and no floor. A result
//     below what a frame needs is refused by plan_vram_reservations() and the CPU draws.
//   * cfg_mb > 0: explicit, clamped to 256..8192 MB as before.
struct E82AutoBudgetIn {
    int32_t  cfg_mb               = 0;
    uint64_t dedicated_vram_bytes = 0ULL;
    uint64_t csp_mem_limit_bytes  = 0ULL;
    uint64_t non_e82_priv_bytes   = 0ULL;
    uint64_t external_vram_bytes  = 0ULL;
    uint64_t gpu_local_budget     = 0ULL;
    uint64_t avail_phys_bytes     = 0ULL;
    uint64_t total_phys_bytes     = 0ULL;
    bool     exempt_hook_active   = false;
    bool     unified_memory       = false;       // integrated graphics: video memory is system RAM
    uint64_t gpu_free_bytes       = UINT64_MAX;  // DXGI budget minus what everything but Engine 82 uses (max = unknown)
};
static constexpr uint64_t kE82AutoCeilBytes   = 3072ULL << 20;
static constexpr uint64_t kE82AutoMinBytes    = 512ULL << 20;
static constexpr uint32_t kE82AutoGpuPct      = 40u;
static constexpr uint32_t kE82AutoRamPct      = 35u;
static constexpr uint64_t kE82UnifiedCeilBytes = 768ULL << 20;
static constexpr uint32_t kE82UnifiedRamPct   = 15u;

inline uint64_t e82_discrete_auto_budget(const E82AutoBudgetIn& in) noexcept {
    if (!in.exempt_hook_active) {
        // Legacy path, slab-aware: dedicated / 2 may reach 3072 MB when CSP's commit headroom (the same 75% safe share
        // the legacy helper derives) covers it; otherwise the legacy clamp applies unchanged.
        const uint64_t legacy = compute_e82_auto_vram_budget(in.cfg_mb, in.dedicated_vram_bytes, in.csp_mem_limit_bytes,
                                                             in.non_e82_priv_bytes, in.external_vram_bytes);
        if (in.dedicated_vram_bytes == 0ULL || in.csp_mem_limit_bytes < (512ULL << 20)) return legacy;
        const uint64_t want = std::clamp<uint64_t>(in.dedicated_vram_bytes / 2ULL, 1024ULL << 20, kE82AutoCeilBytes);
        if (want <= legacy) return legacy;
        constexpr uint64_t kReserve = 768ULL << 20;
        const uint64_t avail = (in.non_e82_priv_bytes < in.csp_mem_limit_bytes &&
                                in.csp_mem_limit_bytes - in.non_e82_priv_bytes > kReserve)
            ? (in.csp_mem_limit_bytes - in.non_e82_priv_bytes - kReserve) : 0ULL;
        const uint64_t safe = (avail / 4ULL) * 3ULL + ((avail % 4ULL) * 3ULL) / 4ULL;
        return std::max<uint64_t>(legacy, std::min<uint64_t>(want, safe));
    }
    const uint64_t gpu = (in.gpu_local_budget > 0ULL) ? in.gpu_local_budget : in.dedicated_vram_bytes;
    if (gpu == 0ULL) return 1024ULL << 20; // unknown adapter: the legacy no-limit base
    const uint64_t gpu_share = (gpu / 100ULL) * kE82AutoGpuPct + ((gpu % 100ULL) * kE82AutoGpuPct) / 100ULL;
    uint64_t target = std::min<uint64_t>(gpu_share, kE82AutoCeilBytes);
    if (in.avail_phys_bytes > 0ULL) {
        const uint64_t ram_cap = (in.avail_phys_bytes / 100ULL) * kE82AutoRamPct +
                                 ((in.avail_phys_bytes % 100ULL) * kE82AutoRamPct) / 100ULL;
        target = std::min<uint64_t>(target, ram_cap);
    }
    const uint64_t floor_ext = (in.external_vram_bytes > UINT64_MAX - kE82AutoMinBytes)
        ? UINT64_MAX : (kE82AutoMinBytes + in.external_vram_bytes);
    const uint64_t floor_b = (gpu_share >= floor_ext) ? floor_ext : kE82AutoMinBytes;
    return std::max<uint64_t>(floor_b, target);
}

inline uint64_t compute_e82_auto_vram_budget_ex(const E82AutoBudgetIn& in) noexcept {
    if (in.cfg_mb > 0) {
        return static_cast<uint64_t>(std::clamp<int32_t>(in.cfg_mb, 256, 8192)) << 20;
    }
    auto pct = [](uint64_t v, uint32_t p) noexcept { return (v / 100ULL) * p + ((v % 100ULL) * p) / 100ULL; };
    uint64_t b = kE82UnifiedCeilBytes;
    if (in.unified_memory) {
        if (in.avail_phys_bytes > 0ULL) b = std::min<uint64_t>(b, pct(in.avail_phys_bytes, kE82UnifiedRamPct));
        if (in.gpu_local_budget > 0ULL) b = std::min<uint64_t>(b, pct(in.gpu_local_budget, kE82AutoGpuPct));
    } else {
        b = e82_discrete_auto_budget(in);
    }
    return std::min<uint64_t>(b, in.gpu_free_bytes);
}

// Pure testable UI-occlusion & PlaybackLease safety guards (Engine 82):
// 1. Detects when CSP itself clipped a CanvasViewRenderer::Paint call strictly narrower
//    than intersect(wrc, dirty_cli_rect) (e.g. a docked/split panel, Light Table overlay,
//    or internal popup overlapping the canvas in main_hwnd's GDI surface), or when dc_clip
//    is completely empty (hidden/occluded canvas tab).
inline bool is_e82_canvas_occluded_by_ui(
    const int32_t wrc[4],
    const int32_t dirty_cli_rect[4],
    const int32_t dc_clip[4]
) noexcept {
    if (!wrc || !dirty_cli_rect || !dc_clip) return true;
    if (wrc[2] <= wrc[0] || wrc[3] <= wrc[1]) return true;
    if (dc_clip[2] <= dc_clip[0] || dc_clip[3] <= dc_clip[1]) return true;
    const int32_t ex0 = (dirty_cli_rect[0] > wrc[0]) ? dirty_cli_rect[0] : wrc[0];
    const int32_t ey0 = (dirty_cli_rect[1] > wrc[1]) ? dirty_cli_rect[1] : wrc[1];
    const int32_t ex1 = (dirty_cli_rect[2] < wrc[2]) ? dirty_cli_rect[2] : wrc[2];
    const int32_t ey1 = (dirty_cli_rect[3] < wrc[3]) ? dirty_cli_rect[3] : wrc[3];
    if (ex1 <= ex0 || ey1 <= ey0) return false;
    return (dc_clip[0] > ex0) || (dc_clip[1] > ey0) || (dc_clip[2] < ex1) || (dc_clip[3] < ey1);
}

// 2. Validates whether ScreenBlitOffscreenToHDC may mount/present Engine 82's canvas-scoped
//    DirectComposition PlaybackLease visual onto `blit_hwnd`. Prevents mounting a DComp
//    visual onto a secondary/floating palette HWND (such as Animation Cels / Light Table),
//    onto a mismatched backing offscreen, outside client bounds, or from a stale paint!
inline bool can_present_e82_playback_lease(
    bool                 live,
    bool                 vp_active,
    bool                 is_lease,
    bool                 is_primary_hwnd,
    bool                 is_tracked_hwnd,
    const void*          blit_offscreen,
    const void*          vp_window_off,
    const D3D11FlipRect& scope_rc,
    int32_t              cli_w,
    int32_t              cli_h,
    uint64_t             vp_age_ms
) noexcept {
    if (!live || !vp_active || !is_lease) return false;
    if (!is_primary_hwnd || !is_tracked_hwnd) return false;
    if (!blit_offscreen || !vp_window_off || blit_offscreen != vp_window_off) return false;
    if (scope_rc.empty() || cli_w <= 0 || cli_h <= 0) return false;
    if (scope_rc.x0 < 0 || scope_rc.y0 < 0 || scope_rc.x1 > cli_w || scope_rc.y1 > cli_h) return false;
    if (vp_age_ms > 200ULL) return false;
    return true;
}

// 2b. Settle coverage guards (Issue #111): never advance SettlePaint -> SettleBlit or detach
//     DirectComposition PlaybackLease on a partial dirty_cli_rect or non-canvas/partial ScreenBlit.
inline bool should_abort_settle_on_scope_change(
    const D3D11FlipRect& mounted_sc,
    const D3D11FlipRect& cur_vp_clip
) noexcept {
    if (mounted_sc.empty() || cur_vp_clip.empty()) return false;
    return (std::abs(mounted_sc.x0 - cur_vp_clip.x0) > 2) ||
           (std::abs(mounted_sc.y0 - cur_vp_clip.y0) > 2) ||
           (std::abs(mounted_sc.x1 - cur_vp_clip.x1) > 2) ||
           (std::abs(mounted_sc.y1 - cur_vp_clip.y1) > 2);
}

inline bool should_check_l0_for_native_mip(uint8_t lk, int32_t l0_span_tiles) noexcept {
    return (lk >= 1u) && (l0_span_tiles > 0) && (l0_span_tiles <= 4096);
}

inline bool is_e82_full_settle_paint(
    const int32_t        eff_cli_rc[4],
    const D3D11FlipRect& scope_rc
) noexcept {
    if (!eff_cli_rc || scope_rc.empty()) return false;
    if (eff_cli_rc[2] <= eff_cli_rc[0] || eff_cli_rc[3] <= eff_cli_rc[1]) return false;
    return (eff_cli_rc[0] <= scope_rc.x0 + 2) &&
           (eff_cli_rc[1] <= scope_rc.y0 + 2) &&
           (eff_cli_rc[2] >= scope_rc.x1 - 2) &&
           (eff_cli_rc[3] >= scope_rc.y1 - 2);
}

inline bool is_e82_covering_settle_blit(
    HWND                 blit_hwnd,
    HWND                 active_hwnd,
    const void*          offscreen,
    const void*          expected_off,
    bool                 has_blit_rc,
    const RECT&          blit_rc,
    const D3D11FlipRect& scope_rc
) noexcept {
    if (!blit_hwnd || !active_hwnd || blit_hwnd != active_hwnd) return false;
    if (expected_off && offscreen && offscreen != expected_off) return false;
    if (scope_rc.empty()) return true;
    if (!has_blit_rc) return false;
    return (blit_rc.left   <= scope_rc.x0 + 2) &&
           (blit_rc.top    <= scope_rc.y0 + 2) &&
           (blit_rc.right  >= scope_rc.x1 - 2) &&
           (blit_rc.bottom >= scope_rc.y1 - 2);
}

// 3. Distinguishes real timeline scrubbing / rapid frame-stepping (>= 2 SetFrame changes
//    within kStepWindowMs) from isolated single SetFrame events (pasting a Light Table layer,
//    inserting/deleting a cel, undo/redo, or clicking a single frame) so stray edits never
//    arm a DirectComposition PlaybackLease!
struct E82ScrubBurstDetector {
    static constexpr uint64_t kStepWindowMs  = 220ULL;
    static constexpr uint64_t kSustainTailMs = 350ULL;

    std::atomic<uint64_t> last_set_ms{0ULL};
    std::atomic<uint64_t> burst_until_ms{0ULL};

    void record_set_frame(uint64_t now_ms) noexcept {
        const uint64_t prev = last_set_ms.exchange(now_ms, std::memory_order_acq_rel);
        if (prev != 0ULL && now_ms >= prev && (now_ms - prev) <= kStepWindowMs) {
            burst_until_ms.store(now_ms + kSustainTailMs, std::memory_order_release);
        }
    }

    // Immediate Frame-1 scrub engagement (Timeline click, keyboard step, or Wintab drag) so the very
    // first non-playback frame change renders on GPU instead of falling through to CPU.
    void arm_immediate(uint64_t now_ms, uint64_t tail_ms = kSustainTailMs) noexcept {
        last_set_ms.store(now_ms, std::memory_order_release);
        const uint64_t target = now_ms + tail_ms;
        uint64_t cur = burst_until_ms.load(std::memory_order_relaxed);
        while (cur < target && !burst_until_ms.compare_exchange_weak(cur, target, std::memory_order_release, std::memory_order_relaxed)) {}
    }

    bool is_burst_active(uint64_t now_ms) const noexcept {
        const uint64_t until = burst_until_ms.load(std::memory_order_acquire);
        return (until != 0ULL) && (now_ms <= until);
    }

    void reset() noexcept {
        last_set_ms.store(0ULL, std::memory_order_release);
        burst_until_ms.store(0ULL, std::memory_order_release);
    }
};

inline constexpr uint64_t kScrubFlipTailMs = 750ULL;

inline bool should_flush_settle_detach_on_msg(
    UINT msg,
    bool scrub_burst_active,
    bool fallback_settle_pending = false
) noexcept {
    if (msg == WM_PAINT || msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) return false;
    if (fallback_settle_pending) return true;
    return !scrub_burst_active;
}

inline bool should_run_sync_settle_timeout_on_msg(UINT msg) noexcept {
    if (msg == WM_PAINT ||
        msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN ||
        msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
        msg == 0x0246u || msg == 0x7FF0u) {
        return false;
    }
    return true;
}

inline bool compute_effective_settle_blit_rect(
    bool        has_blit_rc,
    const RECT& blit_rc,
    int         clip_type,
    const RECT& hdc_clip,
    RECT&       out_rc
) noexcept {
    out_rc = RECT{};
    if (!has_blit_rc || clip_type == NULLREGION || clip_type == ERROR) return false;
    if ((clip_type == SIMPLEREGION || clip_type == COMPLEXREGION) &&
        hdc_clip.right > hdc_clip.left && hdc_clip.bottom > hdc_clip.top) {
        out_rc.left   = (blit_rc.left   > hdc_clip.left)   ? blit_rc.left   : hdc_clip.left;
        out_rc.top    = (blit_rc.top    > hdc_clip.top)    ? blit_rc.top    : hdc_clip.top;
        out_rc.right  = (blit_rc.right  < hdc_clip.right)  ? blit_rc.right  : hdc_clip.right;
        out_rc.bottom = (blit_rc.bottom < hdc_clip.bottom) ? blit_rc.bottom : hdc_clip.bottom;
    } else {
        out_rc = blit_rc;
    }
    return out_rc.right > out_rc.left && out_rc.bottom > out_rc.top;
}

// Verifies that an HDC's complex clip region truly covers every pixel of `rc` (no interior holes).
// GetClipBox() only returns the outer bounding box and can falsely pass when COMPLEXREGION has cutouts.
inline bool is_clip_region_covering_rect(HDC hdc, const RECT& rc) noexcept {
    if (!hdc || rc.right <= rc.left || rc.bottom <= rc.top) return false;
    struct ScopedRgn {
        HRGN h = nullptr;
        ~ScopedRgn() noexcept { if (h) ::DeleteObject(h); }
    };

    ScopedRgn sys_rgn{ ::CreateRectRgn(0, 0, 0, 0) };
    if (!sys_rgn.h) return false;
    const int has_sys = ::GetRandomRgn(hdc, sys_rgn.h, SYSRGN);
    if (has_sys == -1) return false;
    if (has_sys == 1) {
        POINT org{};
        ::GetDCOrgEx(hdc, &org);
        ScopedRgn want_sys{ ::CreateRectRgn(rc.left + org.x, rc.top + org.y, rc.right + org.x, rc.bottom + org.y) };
        ScopedRgn diff{ ::CreateRectRgn(0, 0, 0, 0) };
        if (!want_sys.h || !diff.h) return false;
        const int res = ::CombineRgn(diff.h, want_sys.h, sys_rgn.h, RGN_DIFF);
        if (res != NULLREGION) return false;
    }

    ScopedRgn app_rgn{ ::CreateRectRgn(0, 0, 0, 0) };
    if (!app_rgn.h) return false;
    const int has_app = ::GetClipRgn(hdc, app_rgn.h);
    if (has_app == -1) return false;
    if (has_app == 1) {
        ScopedRgn want_app{ ::CreateRectRgn(rc.left, rc.top, rc.right, rc.bottom) };
        ScopedRgn diff2{ ::CreateRectRgn(0, 0, 0, 0) };
        if (!want_app.h || !diff2.h) return false;
        const int res = ::CombineRgn(diff2.h, want_app.h, app_rgn.h, RGN_DIFF);
        if (res != NULLREGION) return false;
    }
    return true;
}

// Restricts COMPLEXREGION settle-coverage verification to the mounted canvas `scope_rc` when valid,
// so an uninvalidated gap around an unrelated palette repaint (e.g., Info panel timer) never causes a
// false clip rejection when 100% of the canvas scope was covered.
inline bool compute_complex_clip_check_rect(
    const RECT&          settle_rc,
    const D3D11FlipRect& scope_rc,
    RECT&                out_check_rc
) noexcept {
    out_check_rc = RECT{};
    if (!scope_rc.empty()) {
        if (settle_rc.left > scope_rc.x0 || settle_rc.top > scope_rc.y0 ||
            settle_rc.right < scope_rc.x1 || settle_rc.bottom < scope_rc.y1) {
            return false;
        }
        out_check_rc = RECT{ scope_rc.x0, scope_rc.y0, scope_rc.x1, scope_rc.y1 };
        return true;
    }
    if (settle_rc.right <= settle_rc.left || settle_rc.bottom <= settle_rc.top) return false;
    out_check_rc = settle_rc;
    return true;
}

// Ensures synchronous settle teardown (`force_sync=true`) waits until an already-armed
// SettleLatchGate reaches readiness (or bounded max retries) instead of stopping after 1 flush.
// Returns true if the latch reached readiness within the retry budget.
template <typename FlushDwmFn, typename WaitVblankFn, typename QueryStateFn>
inline bool complete_armed_settle_latch_sync(
    SettleLatchGate& latch,
    uint64_t&        now_ms,
    bool&            has_cf,
    uint64_t&        cframe,
    bool             non_pri,
    FlushDwmFn&&     flush_dwm,
    WaitVblankFn&&   wait_vblank,
    QueryStateFn&&   query_state
) noexcept {
    int non_pri_waits = 0;
    for (int tries = 0; tries < 6 && !latch.ready(now_ms, has_cf, cframe); ++tries) {
        flush_dwm();
        query_state(now_ms, has_cf, cframe);
        if (latch.ready(now_ms, has_cf, cframe)) break;
        if (non_pri && non_pri_waits < 2) {
            ++non_pri_waits;
            if (!wait_vblank()) {
                flush_dwm();
            }
            query_state(now_ms, has_cf, cframe);
        }
    }
    return latch.ready(now_ms, has_cf, cframe);
}

inline bool should_preserve_active_playback_lease_on_reentry(
    bool                          vp_active,
    bool                          is_lease,
    bool                          is_main_ren,
    bool                          vp_moved,
    uint64_t                      vp_gen,
    uint64_t                      cur_gen,
    uint64_t                      vp_tile_seq,
    uint64_t                      cur_tile_seq,
    const int32_t*                dirty_cli_rect,
    const GpuViewportFrameParams& vp
) noexcept {
    if (!vp_active || !is_lease || !is_main_ren || vp_moved || !dirty_cli_rect) return false;
    if (vp_gen == 0ULL || vp_gen != cur_gen || vp_tile_seq != cur_tile_seq) return false;
    if (vp.clip_x1 <= vp.clip_x0 || vp.clip_y1 <= vp.clip_y0) return false;
    const int32_t dw = dirty_cli_rect[2] - dirty_cli_rect[0];
    const int32_t dh = dirty_cli_rect[3] - dirty_cli_rect[1];
    if (dw <= 0 || dh <= 0) return true;
    const bool contained =
        (dirty_cli_rect[0] >= vp.clip_x0 - 2) &&
        (dirty_cli_rect[1] >= vp.clip_y0 - 2) &&
        (dirty_cli_rect[2] <= vp.clip_x1 + 2) &&
        (dirty_cli_rect[3] <= vp.clip_y1 + 2);
    if (!contained) return false;
    const int64_t dirty_area = static_cast<int64_t>(dw) * static_cast<int64_t>(dh);
    const int64_t scope_area = static_cast<int64_t>(vp.clip_x1 - vp.clip_x0) *
                               static_cast<int64_t>(vp.clip_y1 - vp.clip_y0);
    return dirty_area < scope_area;
}

// Pure scrub responsiveness helpers:
// 1. When scrubbing at LOD 0 on a scene with heavy full-canvas keyframed lazy (3D) layers, step down
//    to native LOD 1 during active scrub motion (~12 tiles / ~4.8 ms vs ~48 tiles / ~85 ms), refining
//    back to full crisp LOD 0 as soon as the scrub is no longer in motion (cursor paused > kScrubMotionMs
//    while LMB is held, or LMB released): the paused / final frame renders LOD 0 on the GPU, which also
//    materializes CSP's Level-0 3D offscreens so the post-release CPU settle is cheap.
inline constexpr uint64_t kScrubMotionMs = 65ULL;        // frame changes closer than this = scrub in motion
inline constexpr uint64_t kScrubReleaseTailMs = 350ULL;  // GPU Scrub tail after LMB release (final LOD-0 frame)

inline constexpr uint8_t compute_scrub_preview_lod(
    bool    is_scrub_mode,
    uint8_t base_lod,
    uint8_t doc_max_mip,
    bool    has_heavy_always_ensure_lazy,
    bool    scrub_in_motion = true
) noexcept {
    if (is_scrub_mode && scrub_in_motion && base_lod == 0u && doc_max_mip >= 1u && has_heavy_always_ensure_lazy) {
        return 1u;
    }
    return base_lod;
}

// A scrub is "in motion" while frame changes keep arriving within kScrubMotionMs and no LMB release happened
// since the last change (last_release_ms >= last_frame_change_ms = released: refine to LOD 0). 0 = never.
inline constexpr bool compute_scrub_in_motion(
    uint64_t now_ms,
    uint64_t last_frame_change_ms,
    uint64_t last_release_ms
) noexcept {
    if (last_frame_change_ms == 0ULL) return false;
    if (last_release_ms != 0ULL && last_release_ms >= last_frame_change_ms) return false;
    const uint64_t age = (now_ms > last_frame_change_ms) ? (now_ms - last_frame_change_ms) : 0ULL;
    return age <= kScrubMotionMs;
}

// Compute the visible tile window at composite LOD `lod_k` through the unified ViewMap (+ edge apron, P2-4).
// matrix6 maps view -> CSP's view mip level; composite LOD `lod_k` scales it by 2^(view_mip - lod_k), which
// is 0.5 when Scrub preview steps coarser (lod_k = 1 > view_mip = 0) and 2^k when P1-15 caps finer (lod_k < view_mip).
inline void compute_view_window_for_lod(
    const GpuViewportFrameParams& vp, int32_t canvas_w, int32_t canvas_h,
    uint8_t view_mip, uint8_t lod_k,
    int32_t& out_lod_w, int32_t& out_lod_h, double& out_mip_scale, gp::ViewWindow& out_win
) noexcept {
    out_lod_w     = std::max<int32_t>(1, (canvas_w + (1 << lod_k) - 1) >> lod_k);
    out_lod_h     = std::max<int32_t>(1, (canvas_h + (1 << lod_k) - 1) >> lod_k);
    const int32_t mip_diff = static_cast<int32_t>(view_mip) - static_cast<int32_t>(lod_k);
    out_mip_scale = std::ldexp(1.0, mip_diff);
    out_win = gp::ViewWindow{};
    out_win.lod          = gp::Lod{ lod_k };
    out_win.canvas_w_lod = out_lod_w;
    out_win.canvas_h_lod = out_lod_h;
    if (vp.all_surround) return;
    GpuViewportFrameParams tmp_vp = vp;
    tmp_vp.mip_scale = out_mip_scale;
    tmp_vp.lvl0_w    = out_lod_w;
    tmp_vp.lvl0_h    = out_lod_h;
    const D3D11FlipRect vis_rc = compute_gpu_vp_canvas_aabb(tmp_vp);
    if (vis_rc.empty()) return;
    const uint32_t mips_used = gp::mips_used_for_scale(ViewMap::from(tmp_vp).texels_per_px());
    out_win = gp::tiles_for_visible_rect(vis_rc.x0, vis_rc.y0, vis_rc.x1, vis_rc.y1, gp::Lod{ lod_k },
                                         out_lod_w, out_lod_h, gp::window_apron_px(mips_used));
}

// Presentable-surface invariant: PaintVerdict::BypassCpuPaint must NEVER be returned unless
// try_present_playback_lease() actually has a valid surface (or solid surround / blank white) to present.
inline constexpr bool is_vp_params_presentable(const GpuViewportFrameParams& p) noexcept {
    return p.all_surround || p.blank_white || (p.external_canvas_srv != nullptr);
}

// 2. Materialize budget per interactive mode: PanZoom gets >= 80ms one-shot (reused across dozens of
//    pan frames); Scrub gets >= 24ms so active 3D layers materialize cleanly; Playback gets >= 40ms
//    (one 24fps frame) so multi-layer 3D scenes materialize all layers without starving layers 2..N
//    and warm E51v4 so subsequent loop frames hit in <0.2ms. When active pan/zoom/rotate input is
//    held during Playback, drop straight to cfg_ms so UI-thread pan responsiveness is never starved.
inline constexpr uint32_t compute_lazy_mat_budget_ms(
    uint32_t cfg_ms,
    bool     is_pan_zoom,
    bool     is_scrub,
    uint8_t  lod_k,
    bool     input_active = false
) noexcept {
    (void)lod_k;
    if (is_pan_zoom) return (cfg_ms > 80u) ? cfg_ms : 80u;
    if (is_scrub)    return (cfg_ms > 24u) ? cfg_ms : 24u;
    if (input_active) return cfg_ms;
    return (cfg_ms > 40u) ? cfg_ms : 40u;
}

// Pure viewport-motion helper: CSP pure panning mutates CanvasViewRenderer +0xF8 (scroll_xy ->
// origin_x/y & view_bias_x/y) without modifying +0xC8 (matrix6). Compare BOTH matrix6 and scroll
// origin/bias so pure pans are detected while static cursor-hover repaints stay false.
inline bool has_vp_transform_moved(
    bool         has_prev,
    const double prev_m6[6],
    int32_t      prev_org_x,
    int32_t      prev_org_y,
    double       prev_bias_x,
    double       prev_bias_y,
    const double cur_m6[6],
    int32_t      cur_org_x,
    int32_t      cur_org_y,
    double       cur_bias_x,
    double       cur_bias_y
) noexcept {
    if (!has_prev) return true;
    if (cur_org_x != prev_org_x || cur_org_y != prev_org_y) return true;
    if (cur_bias_x != prev_bias_x || cur_bias_y != prev_bias_y) return true;
    return std::memcmp(cur_m6, prev_m6, sizeof(double) * 6u) != 0;
}

// Deferred-tile convergence for a held-still PanZoom / Scrub gesture. A frame that hit the streaming deadline
// (has_missing_content) or deferred lazy materialization is not pan-reusable, yet nothing repaints it while the
// cursor pauses with the button still held. One rate-limited follow-up invalidate per paint, capped per gesture,
// finishes the stream; genuinely full pools (pool / memo exhausted) never retry (no repaint spin).
struct DeferredConvergenceState {
    uint64_t last_post_ms = 0ULL;
    uint32_t retries      = 0u;
    bool     pending      = false; // rate-limited: the idle tick posts once the interval has elapsed
    bool     capped       = false; // retry cap reached for this gesture (telemetry edge)
};

inline constexpr uint64_t kConvergeMinIntervalMs = 16ULL;
inline constexpr uint32_t kConvergeMaxRetries    = 6u;

inline bool should_request_deferred_convergence(
    DeferredConvergenceState& st,
    bool                      interactive_mode,   // PanZoom / Scrub frame of a Playing session
    bool                      frame_changed,      // new transform, frame, or content since the last present
    bool                      exact,
    bool                      has_missing_content,
    uint32_t                  mat_deferred,
    bool                      pool_exhausted,
    bool                      memo_exhausted,
    uint64_t                  now_ms,
    uint64_t                  min_interval_ms = kConvergeMinIntervalMs,
    uint32_t                  max_retries     = kConvergeMaxRetries
) noexcept {
    if (frame_changed) {
        st.retries = 0u;
        st.capped  = false;
    }
    const bool incomplete = has_missing_content || mat_deferred > 0u;
    if (!incomplete) {
        if (exact) {
            st.retries = 0u;
            st.capped  = false;
        }
        st.pending = false;
        return false;
    }
    if (!interactive_mode || pool_exhausted || memo_exhausted) {
        st.pending = false;
        return false;
    }
    if (st.retries >= max_retries) {
        st.pending = false;
        st.capped  = true;
        return false;
    }
    if (st.last_post_ms != 0ULL && now_ms >= st.last_post_ms && (now_ms - st.last_post_ms) < min_interval_ms) {
        st.pending = true;
        return false;
    }
    st.pending      = false;
    st.last_post_ms = now_ms;
    ++st.retries;
    return true;
}

// Idle-tick half of the gate: a rate-limited request posts once its interval has elapsed (still held).
inline bool should_flush_pending_convergence(
    DeferredConvergenceState& st,
    bool                      still_held,
    uint64_t                  now_ms,
    uint64_t                  min_interval_ms = kConvergeMinIntervalMs,
    uint32_t                  max_retries     = kConvergeMaxRetries
) noexcept {
    if (!st.pending) return false;
    if (!still_held || st.retries >= max_retries) {
        st.pending = false;
        return false;
    }
    if (now_ms >= st.last_post_ms && (now_ms - st.last_post_ms) < min_interval_ms) return false;
    st.pending      = false;
    st.last_post_ms = now_ms;
    ++st.retries;
    return true;
}

// Pure reuse gate for interactive pan/zoom/rotate: when the user is actively panning/zooming on
// the same (content_gen, tile_write_seq, doc_id), allow re-projecting last_rendered_srv_ ONLY when
// the frame is exact OR has zero missing/deferred/holey tiles (i.e. only clean same-LOD resident
// stale lazy tiles deferred). Frames with deferred uploads, missing tiles, coarser fallbacks, or
// transparent holes must NEVER be frozen across a pan/zoom/rotate gesture.
// E82 Pillar 3 (Section 5.3): a frame that cannot improve until the generation changes (last_rendered_final_) is
// reusable by a duplicate WM_PAINT with the same window.
inline constexpr bool can_reuse_inexact_frame_for_pan(
    bool pan_input_active,
    bool last_rendered_exact,
    bool last_rendered_pan_reusable,
    bool last_rendered_final = false
) noexcept {
    return last_rendered_exact || last_rendered_final || (pan_input_active && last_rendered_pan_reusable);
}

// E82 Pillar 3 (Section 5.3): an inexact frame is final for its (content_gen, tile_write_seq) when nothing is missing,
// nothing streams, nothing was deferred, the Stale notes were not capped and every Stale note is a pose tile CSP already
// rendered for this generation (is_ensured): another paint could only repeat it.
inline constexpr bool compute_last_rendered_final(
    bool     exact,
    bool     has_missing_content,
    uint32_t stream_wants,
    uint32_t mat_deferred,
    size_t   stale_notes,
    bool     all_stale_ensured_pose
) noexcept {
    return !exact && !has_missing_content && stream_wants == 0u && mat_deferred == 0u &&
           stale_notes < gp::kMaxMatReqs && all_stale_ensured_pose;
}

// 3. Two-tier idle reclaim: heavy VRAM frees at 45s idle, while the lightweight D3D11 device + precompiled
//    shaders stay warm for 300s (5 min) when memory is not under pressure so resuming scrubbing after a short
//    drawing break has 0 ms device-creation overhead. Under pressure: 5s only when it is critical (the
//    composite cache is paused, pause_comp), 20s under mild pressure so a 6s pause between scrubs / playbacks
//    keeps the warm GPU poses (no salt bump + ~134 ms cold start).
inline constexpr uint64_t kIdleReclaimCriticalMs     = 5000ULL;
inline constexpr uint64_t kIdleReclaimMildPressureMs = 20000ULL;
// gpu_playback_idle_pressure_ms (5000..60000, default 20000) drives the mild-pressure tier (canonical design 4.5).
inline constexpr uint64_t kIdlePressureMinMs = 5000ULL;
inline constexpr uint64_t kIdlePressureMaxMs = 60000ULL;
inline constexpr uint64_t idle_reclaim_timeout_ms(
    bool     under_pressure,
    bool     critical_pressure,
    uint64_t normal_timeout_ms,
    uint64_t mild_pressure_ms = kIdleReclaimMildPressureMs
) noexcept {
    const uint64_t mild = (mild_pressure_ms < kIdlePressureMinMs) ? kIdlePressureMinMs
                        : ((mild_pressure_ms > kIdlePressureMaxMs) ? kIdlePressureMaxMs : mild_pressure_ms);
    if (critical_pressure) return (normal_timeout_ms < kIdleReclaimCriticalMs) ? normal_timeout_ms : kIdleReclaimCriticalMs;
    if (under_pressure)    return (normal_timeout_ms < mild) ? normal_timeout_ms : mild;
    return normal_timeout_ms;
}

// E82 pose hygiene (canonical design Section 4.4): one apply_pose_config_ui() call bumps the pose salt at most once.
// The first device and the first document have nothing to invalidate (both are already in every key).
struct PoseConfigState {
    bool     applied  = false;
    uint64_t dev_gen  = 0ULL;
    uint64_t doc_id   = 0ULL;
};
struct PoseConfigStep {
    bool bump  = false; // bump the pose salt once
    bool purge = false; // purge every pose page / canonical space (feature turned off)
};
inline PoseConfigStep pose_config_transition(PoseConfigState& st, bool want, bool engine_ready, uint64_t dev_gen,
                                             uint64_t doc_id) noexcept {
    PoseConfigStep r{};
    if (want != st.applied) {
        r.purge   = !want && engine_ready;
        r.bump    = true;
        st.applied = want;
    }
    if (engine_ready && dev_gen != st.dev_gen) {
        r.bump = r.bump || (st.dev_gen != 0ULL);
        st.dev_gen = dev_gen;
    }
    if (doc_id != 0ULL && doc_id != st.doc_id) {
        r.bump = r.bump || (st.doc_id != 0ULL);
        st.doc_id = doc_id;
    }
    return r;
}
// critical_pressure defaults to true so a caller that only knows "under pressure" keeps the 5s behaviour.
inline constexpr bool should_shutdown_idle_d3d_device(
    uint64_t idle_ms,
    bool     under_pressure,
    uint64_t dev_idle_timeout_ms = 300000ULL,
    bool     critical_pressure = true
) noexcept {
    return idle_ms >= idle_reclaim_timeout_ms(under_pressure, under_pressure && critical_pressure, dev_idle_timeout_ms);
}

// 4. Issue #93 / PR 1E / Issue #109 format & mip guards:
//    - Accept both 8-bit ([off+0xD0] == 0) and 1-bit packed monochrome ([off+0xD0] == 1, MSB-first
//      32 B/row, CSP 0x143450A00 / 0x1434D21B0) raster planes:
//        * 1-bit: abpp==1 && (rbpp==0 single-ink mono || rbpp==1 B+W mono)
//        * 8-bit: abpp==1 && (rbpp==4 RGB || rbpp==1 Gray || rbpp==0 alpha-only) || (abpp==0 && rbpp==4)
//    - Masks accept abpp==1 with bit1 in {0, 1} (8-bit masks & 1-bit binary masks 0x1434509B0).
//    - Alpha-only (rbpp==0) tiles pack as 0x00FFFFFF | (A << 24) and ALWAYS route through
//      gp::resolve_colorize() -> OpCode::Colorize (src_alpha: RGB = sub_color) or Stock; never Plain.
//    - Never treat an unallocated dirty mipmap child (tb == 0 && !clean) or an unbuilt child covering
//      an occupied Level-0 region as clean for lod >= 2 downsampling.
inline constexpr bool is_e82_color_format_supported(int32_t abpp, int32_t rbpp, int32_t bit1_flag) noexcept {
    if (bit1_flag == 1) return (abpp == 1 && (rbpp == 0 || rbpp == 1));
    if (bit1_flag != 0) return false;
    return (abpp == 1 && (rbpp == 4 || rbpp == 1 || rbpp == 0)) || (abpp == 0 && rbpp == 4);
}

inline constexpr bool is_e82_mask_format_supported(int32_t abpp, int32_t bit1_flag) noexcept {
    return (abpp == 1) && (bit1_flag == 0 || bit1_flag == 1);
}

inline constexpr bool is_e82_empty_eager_color_offscreen(
    bool is_mask, bool lazy, int32_t w, int32_t h, int32_t tx, int32_t ty,
    int32_t tw, int32_t th, const void* te_beg, uint8_t def_fill
) noexcept {
    (void)te_beg;
    if (is_mask || lazy || tw != 256 || th != 256 || def_fill != 0u) return false;
    // Issue #111 P2: only skip genuinely 0-sized grids; non-zero grid with null te_beg falls back to Stock.
    return (w == 0 || h == 0 || tx == 0 || ty == 0);
}

inline constexpr bool should_e82_child_tile_be_clean(bool clean, uintptr_t tb, bool tile_occupied) noexcept {
    if (!clean) return false;
    if (tb == 0u && tile_occupied) return false;
    return true;
}

inline constexpr bool should_e82_clear_surface_cache(
    uint64_t tile_write_seq,
    uint64_t cached_seq,
    uint64_t content_gen,
    uint64_t cached_gen,
    size_t   cache_size
) noexcept {
    if (tile_write_seq == 0ULL || tile_write_seq != cached_seq) return true;
    if (content_gen != 0ULL && content_gen != cached_gen) return true;
    if (cache_size > 4096u) return true;
    return false;
}

inline constexpr bool should_reengage_gpu_during_settle(
    bool want_gpu,
    bool has_fresh_gesture_input
) noexcept {
    return want_gpu && has_fresh_gesture_input;
}

inline constexpr bool should_defer_pan_for_brush_commit(
    bool     session_is_idle,
    uint64_t now_ms,
    uint64_t last_brush_write_ms,
    uint64_t guard_ms = 50ULL
) noexcept {
    return session_is_idle &&
           last_brush_write_ms != 0ULL &&
           now_ms >= last_brush_write_ms &&
           (now_ms - last_brush_write_ms) <= guard_ms;
}

inline constexpr bool should_fallback_on_armed_read_failure(
    bool     session_is_armed,
    uint32_t read_failures
) noexcept {
    return session_is_armed && read_failures > 0u;
}

inline constexpr bool is_native_mip_write_seq_stale(
    uint64_t mip_write_seq,
    uint64_t max_child_write_seq
) noexcept {
    return max_child_write_seq != 0ULL && max_child_write_seq > mip_write_seq;
}

inline constexpr bool should_clear_vp_timers_on_space_up(
    bool lmb_down,
    bool mmb_down,
    bool vp_drag_lmb_hold
) noexcept {
    return !mmb_down && !(lmb_down && vp_drag_lmb_hold);
}

inline constexpr bool should_clear_vp_timers_on_nav_release(
    bool lmb_down,
    bool mmb_down,
    bool space_down,
    bool vp_drag_lmb_hold,
    bool smooth_animating
) noexcept {
    if (smooth_animating || mmb_down) return false;
    if (lmb_down && (space_down || vp_drag_lmb_hold)) return false;
    return true;
}

inline constexpr bool should_keydown_invalidate_e82_scene(
    uint32_t vk,
    bool     is_auto_repeat,
    bool     ctrl_down
) noexcept {
    if (vk == VK_SPACE || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
        vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) {
        return false;
    }
    if (!is_auto_repeat || ctrl_down) return true;
    switch (vk) {
        case VK_PRIOR:
        case VK_NEXT:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_BACK:
        case VK_DELETE:
        case VK_OEM_COMMA:
        case VK_OEM_PERIOD:
        case VK_ADD:
        case VK_SUBTRACT:
        case VK_OEM_PLUS:
        case VK_OEM_MINUS:
            return true;
        default:
            return false;
    }
}

enum class WinOverlayLineCapture : uint8_t {
    PassThroughOnly      = 0,
    CaptureAndSwallow    = 1,
    CaptureAndPassThrough = 2
};

inline WinOverlayLineCapture classify_window_overlay_line_capture(
    int32_t cx0, int32_t cy0, int32_t cx1, int32_t cy1,
    int32_t vx0, int32_t vy0, int32_t vx1, int32_t vy1,
    float x0, float y0, float x1, float y1, int32_t thickness,
    int32_t out_clamped[4]
) noexcept {
    if (cx0 >= vx0 && cy0 >= vy0 && cx1 <= vx1 && cy1 <= vy1) {
        out_clamped[0] = cx0;
        out_clamped[1] = cy0;
        out_clamped[2] = cx1;
        out_clamped[3] = cy1;
        return WinOverlayLineCapture::CaptureAndSwallow;
    }
    out_clamped[0] = std::max<int32_t>(cx0, vx0);
    out_clamped[1] = std::max<int32_t>(cy0, vy0);
    out_clamped[2] = std::min<int32_t>(cx1, vx1);
    out_clamped[3] = std::min<int32_t>(cy1, vy1);
    if (out_clamped[2] <= out_clamped[0] || out_clamped[3] <= out_clamped[1]) {
        return WinOverlayLineCapture::PassThroughOnly;
    }
    const int32_t pad = std::max<int32_t>(1, thickness);
    const int32_t lx0 = static_cast<int32_t>(std::floor(std::min(x0, x1))) - pad;
    const int32_t ly0 = static_cast<int32_t>(std::floor(std::min(y0, y1))) - pad;
    const int32_t lx1 = static_cast<int32_t>(std::ceil(std::max(x0, x1))) + pad;
    const int32_t ly1 = static_cast<int32_t>(std::ceil(std::max(y0, y1))) + pad;
    if (lx1 <= out_clamped[0] || lx0 >= out_clamped[2] ||
        ly1 <= out_clamped[1] || ly0 >= out_clamped[3]) {
        return WinOverlayLineCapture::PassThroughOnly;
    }
    return WinOverlayLineCapture::CaptureAndPassThrough;
}

// 5. Issue #113: pure CSP 5.2.1.0 ancestor-keyframe propagation & leaf lowering resolver.
//    Verified against CSP 5.2.1.0 disassembly (0x1425FD800 -> 0x1423C8160, 0x1423C9910, 0x1424F71D0):
//    - CSP has NO folder-level transform step in its compositor; instead every descendant of an
//      active keyframed folder / Animation Folder / enabled 2D Camera receives PropID 0x083F = 1
//      (while PropID 0x0840 remains 0 on forced children) and bakes the effective 0x0834 matrix
//      directly into its own [+0xB8] / [+0xC8] render cache during EnsureRendered / EnsureMask.
//    - Inside an Animation Folder (PropID 0x07D0 != 0), 0x1423C9910 ALWAYS resolves to the
//      enclosing Animation Folder's 0x0834; outside, every active node owns its cumulative 0x0834.
//    - Disabled 2D Camera folders (HasProp(0x0A8C) && PropInt(0x0AA0) == 0) leave 0x083F = 0.
struct E82AncKfContext {
    LayerAffine2x3 parent_xf         = LayerAffine2x3::identity();
    bool           anc_kf_active     = false;
    bool           in_anim_folder    = false;
    bool           anc_kf_non_aff    = false;
    // Bug A (verified @ KF_RenderL0 0x1423C7AF0..0x1423C7C24): Animation Folder's PropID 0x0852 topLeft.
    bool           anim_xf_from_0834 = false;
    int32_t        anim_ox_852       = 0;
    int32_t        anim_oy_852       = 0;
};

struct E82NodeKfInputs {
    bool           is_folder             = false;
    bool           is_paper              = false;
    bool           is_special_lazy       = false; // is_3d || is_vector || is_text
    bool           is_anim_folder        = false; // PropID 0x07D0 != 0
    bool           is_disabled_2d_camera = false; // HasProp(0x0A8C) && PropInt(0x0AA0) == 0
    bool           inactive_cel          = false;
    bool           mask_on               = false;
    bool           prop_840              = false;
    bool           prop_83f              = false;
    bool           has_kf_xf             = false;
    bool           kf_from_0834          = false;
    bool           kf_from_0064          = false; // Image Material PropID 0x0064
    bool           kf_from_0a8c          = false; // Enabled 2D Camera PropID 0x0A8C (already inverted + 0x0A96)
    bool           kf_is_affine          = false;
    bool           has_0848              = false; // untransformed raster source swapped into mipmap
    bool           has_0852              = false; // PropID 0x0852 keyframe bbox origin
    int32_t        ox_852                = 0;
    int32_t        oy_852                = 0;
    bool           has_0854              = false; // PropID 0x0854 untransformed source offset
    int32_t        ox_854                = 0;
    int32_t        oy_854                = 0;
    int32_t        pos_x                 = 0;     // [layer+0x180]
    int32_t        pos_y                 = 0;     // [layer+0x184]
    int32_t        cache_off_x           = 0;     // [layer+0x188]
    int32_t        cache_off_y           = 0;     // [layer+0x18C]
    LayerAffine2x3 local_xf              = LayerAffine2x3::identity();
    bool           kf_is_homography      = false; // PR 4: decoded projective (mode 2/3) xf, local_h valid
    gp::LayerHomography3x3 local_h{};             // PR 4: forward projective map of the 0x0834 / 0x0064 xf
};

struct E82NodeKfResult {
    bool            facts_has_keyframes  = false;
    bool            facts_kf_affine_ok   = false;
    bool            facts_folder_kf_mask = false;
    bool            clear_lazy_node_xf   = false;
    bool            lazy_always_ensure   = false;
    bool            use_kf_ox            = false;
    int32_t         kf_ox                = 0;
    int32_t         kf_oy                = 0;
    LayerAffine2x3  node_xf              = LayerAffine2x3::identity();
    E82AncKfContext child_ctx{};
    // PR 4: projective leaf (XformKind::Homography). node_xf is identity while has_node_h is set.
    bool                   facts_kf_homography_ok = false;
    bool                   has_node_h             = false;
    gp::LayerHomography3x3 node_h{};
    // E82 canonical 3D (special-lazy branch only): the affine CSP bakes into [+0xB8]. Inside an Animation Folder whose
    // 0x0834 is affine it is that folder's parent_xf; otherwise the layer's own affine 0x0834. Anything else (2D camera,
    // non-affine, 0x0064) is invalid (not canonical). Never changes node_xf or any other output.
    bool                   baked_xf_valid         = false;
    LayerAffine2x3         baked_xf               = LayerAffine2x3::identity();
};

inline E82NodeKfResult resolve_e82_node_kf_state(
    const E82NodeKfInputs& in,
    const E82AncKfContext& anc
) noexcept {
    E82NodeKfResult res{};
    res.node_xf   = anc.parent_xf;
    res.child_ctx = anc;
    const bool kf_active = in.prop_83f || (in.prop_840 && !in.is_disabled_2d_camera);

    if (in.is_folder) {
        res.facts_folder_kf_mask = kf_active && in.mask_on;
        res.facts_has_keyframes  = kf_active && in.has_kf_xf;
        res.facts_kf_affine_ok   = in.has_kf_xf && in.kf_is_affine;
        LayerAffine2x3 folder_xf = anc.parent_xf;
        if (kf_active && in.has_kf_xf && in.kf_is_affine) {
            if (in.kf_from_0834) {
                folder_xf = in.local_xf;
            } else if (in.kf_from_0a8c) {
                // Bug B (Cam2D_1 0x1424F6610): camera view applies AFTER child/parent transform.
                folder_xf = LayerAffine2x3::mul(in.local_xf, anc.parent_xf);
            } else {
                folder_xf = LayerAffine2x3::mul(anc.parent_xf, in.local_xf);
            }
        }
        res.child_ctx.in_anim_folder = anc.in_anim_folder || in.is_anim_folder;
        res.child_ctx.anc_kf_active  = anc.anc_kf_active || (kf_active && !in.is_disabled_2d_camera);
        if (in.is_anim_folder) {
            // 0x1423C9910: Animation Folder's 0x0834 governs all descendants regardless of child 0x0834.
            res.child_ctx.parent_xf         = folder_xf;
            res.child_ctx.anc_kf_non_aff    = (kf_active && in.has_kf_xf && !in.kf_is_affine);
            res.child_ctx.anim_xf_from_0834 = (kf_active && in.has_kf_xf && in.kf_is_affine && in.kf_from_0834);
            res.child_ctx.anim_ox_852       = (res.child_ctx.anim_xf_from_0834 && in.has_0852) ? in.ox_852 : 0;
            res.child_ctx.anim_oy_852       = (res.child_ctx.anim_xf_from_0834 && in.has_0852) ? in.oy_852 : 0;
        } else if (!anc.in_anim_folder) {
            res.child_ctx.parent_xf      = folder_xf;
            res.child_ctx.anc_kf_non_aff = anc.anc_kf_non_aff || (kf_active && in.has_kf_xf && !in.kf_is_affine);
        }
        res.node_xf = res.child_ctx.parent_xf;
        return res;
    }

    if (in.is_paper) {
        res.node_xf = LayerAffine2x3::identity();
        return res;
    }

    if (in.is_special_lazy) {
        // 3D / Vector / Text: EnsureRendered bakes 0x1423C9910 directly into [+0xB8] whenever 0x083F == 1
        // (or on an inactive cel under an Animation Folder, whose 0x0834 0x1423C9910 reads directly).
        const bool anim_baked  = in.prop_83f || (in.inactive_cel && anc.in_anim_folder && anc.anc_kf_active);
        const bool anim_active = kf_active || anc.anc_kf_active;
        res.facts_has_keyframes = anim_active || !anc.parent_xf.is_identity();
        res.clear_lazy_node_xf  = in.kf_from_0834 || anim_baked;
        // Static 3D/vector/text layers under a non-keyframed static parent transform do NOT change
        // per frame; only animated layers (own or ancestor keyframes) need per-frame EnsureRendered.
        res.lazy_always_ensure  = anim_active;
        res.node_xf             = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
        if (anc.in_anim_folder) {
            if (anc.anim_xf_from_0834 && !anc.anc_kf_non_aff) {
                res.baked_xf_valid = true;
                res.baked_xf       = anc.parent_xf;
            }
        } else if (in.has_kf_xf && in.kf_from_0834 && in.kf_is_affine && !in.kf_from_0a8c && !in.kf_from_0064 &&
                   !in.kf_is_homography) {
            res.baked_xf_valid = true;
            res.baked_xf       = in.local_xf;
        }
        return res;
    }

    // Leaf raster layer
    if (kf_active) {
        res.lazy_always_ensure = true;
        if (in.mask_on) {
            // Masked keyframed raster (own or inherited 0x083F): route via KeyframedMask / NonAffineKeyframe RenderCache.
            const bool non_aff = (in.has_kf_xf && !in.kf_is_affine) || (anc.in_anim_folder && anc.anc_kf_non_aff);
            res.facts_has_keyframes = true;
            res.facts_kf_affine_ok  = !non_aff;
            res.clear_lazy_node_xf  = in.kf_from_0834 || in.prop_83f;
            res.node_xf             = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
            return res;
        }
        // Bug C: Image Material (0x0064) inside an Animation Folder combines 0x0064 + AnimFolder 0x0834 inside
        // CSP's [+0xB8] cache (0x1423C7C4C); route via RenderCache so 0x0064 scale/rotation/pos is never dropped!
        if (!in.has_0848 || (anc.in_anim_folder && in.kf_from_0064)) {
            // Safety invariant: [+0xB8] is already transformed by CSP (no untransformed 0x0848 source).
            // Route via NonAffineKeyframe RenderCache so we NEVER double-transform [+0xB8]!
            res.facts_has_keyframes = true;
            res.facts_kf_affine_ok  = false;
            res.clear_lazy_node_xf  = in.kf_from_0834 || in.prop_83f;
            res.node_xf             = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
            return res;
        }
        // Unmasked raster with untransformed 0x0848/0x0854 source -> 1x GPU AffineResample (or RenderCache if non-affine).
        const int32_t base_ox = in.has_0854 ? in.ox_854 : in.cache_off_x;
        const int32_t base_oy = in.has_0854 ? in.oy_854 : in.cache_off_y;
        if (anc.in_anim_folder) {
            if (anc.anc_kf_non_aff) {
                res.facts_has_keyframes = true;
                res.facts_kf_affine_ok  = false;
                res.clear_lazy_node_xf  = in.prop_83f;
                res.node_xf             = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
            } else {
                // Bug A (verified @ 0x1423C7AF0..0x1423C7C24): inside AnimFolder, CSP adds [layer+0x180]
                // to both src_off (ox_854 - anim_ox_852) and dst_off so canvas = M_anim(p + ox_854 - anim_ox_852 + pos).
                res.facts_has_keyframes = false;
                res.node_xf             = anc.parent_xf;
                res.use_kf_ox           = true;
                res.kf_ox               = base_ox - anc.anim_ox_852 + in.pos_x;
                res.kf_oy               = base_oy - anc.anim_oy_852 + in.pos_y;
            }
            return res;
        }
        res.facts_has_keyframes = in.has_kf_xf;
        res.facts_kf_affine_ok  = in.has_kf_xf && in.kf_is_affine;
        if (in.has_kf_xf && in.kf_is_affine) {
            if (in.kf_from_0834) {
                // Bug A (verified @ 0x1423C7AF0..0x1423C7C29): outside AnimFolder, CSP renders
                // M_0834(p + ox_854 - ox_852_self) at [layer+0x188] and composites [+0xB8] at [+0x180]+[+0x188],
                // yielding canvas = M_0834(p + ox_854 - ox_852_self) + [layer+0x180].
                res.node_xf    = in.local_xf;
                res.node_xf.tx += static_cast<double>(in.pos_x);
                res.node_xf.ty += static_cast<double>(in.pos_y);
                res.use_kf_ox  = true;
                res.kf_ox      = base_ox - (in.has_0852 ? in.ox_852 : 0);
                res.kf_oy      = base_oy - (in.has_0852 ? in.oy_852 : 0);
            } else {
                res.node_xf = LayerAffine2x3::mul(anc.parent_xf, in.local_xf);
            }
        } else if (in.has_kf_xf && in.kf_is_homography && (in.kf_from_0834 || in.kf_from_0064)) {
            // PR 4: projective (mode 2/3) keyframe over the untransformed 0x0848 source. Same placement as the
            // affine Bug A path: canvas = H_0834(p + ox_854 - ox_852_self) + [layer+0x180] (0x0834 is cumulative);
            // Image Material 0x0064 composes with the ancestor affine like the affine 0x0064 path.
            const gp::LayerHomography3x3 parent_h = gp::LayerHomography3x3::from_affine(anc.parent_xf);
            if (in.kf_from_0834) {
                res.node_h    = gp::LayerHomography3x3::compose(
                    gp::LayerHomography3x3::scale_translate(1.0, 1.0, static_cast<double>(in.pos_x), static_cast<double>(in.pos_y)), in.local_h);
                res.use_kf_ox = true;
                res.kf_ox     = base_ox - (in.has_0852 ? in.ox_852 : 0);
                res.kf_oy     = base_oy - (in.has_0852 ? in.oy_852 : 0);
            } else {
                res.node_h = gp::LayerHomography3x3::compose(parent_h, in.local_h);
            }
            gp::LayerHomography3x3 probe{};
            res.facts_kf_homography_ok = res.node_h.finite() && res.node_h.invert(probe) && !res.node_h.is_affine();
            res.has_node_h             = res.facts_kf_homography_ok;
            res.node_xf                = res.has_node_h ? LayerAffine2x3::identity() : anc.parent_xf;
            if (!res.has_node_h) {
                // Degenerate / singular decode: keep the verified CspLazy RenderCache route.
                res.clear_lazy_node_xf = in.kf_from_0834 || in.prop_83f;
                res.node_xf            = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
                res.use_kf_ox          = false;
            }
        } else if (in.has_kf_xf && !in.kf_is_affine) {
            res.clear_lazy_node_xf = in.kf_from_0834 || in.prop_83f;
            res.node_xf            = res.clear_lazy_node_xf ? LayerAffine2x3::identity() : anc.parent_xf;
        } else {
            res.node_xf   = anc.parent_xf;
            res.use_kf_ox = true;
            res.kf_ox     = base_ox + in.pos_x;
            res.kf_oy     = base_oy + in.pos_y;
        }
        return res;
    }

    res.node_xf = anc.parent_xf;
    return res;
}

// E82 pose hygiene (canonical design Section 4.2): the admission verdict of one pose is fixed for a
// (content_gen, tile_write_seq), so the pre-plan build and both paint builds of one frame agree (no key drift).
// `can_decide` false (the pre-plan worker may own the pool) returns Admit without memoizing.
class PoseAdmitMemo {
public:
    void begin(uint64_t content_gen, uint64_t tile_write_seq) noexcept {
        if (content_gen == 0ULL || content_gen != gen_ || tile_write_seq != seq_) {
            m_.clear();
            gen_ = content_gen;
            seq_ = tile_write_seq;
        }
    }
    void clear() noexcept { m_.clear(); }
    bool find(uint64_t page_key, gp::PoseAdmit& out) const noexcept {
        auto it = m_.find(page_key);
        if (it == m_.end()) return false;
        out = it->second;
        return true;
    }
    void set(uint64_t page_key, gp::PoseAdmit v) {
        if (m_.size() < 4096u || m_.find(page_key) != m_.end()) m_[page_key] = v;
    }
    template <typename DecideFn>
    gp::PoseAdmit get(uint64_t page_key, bool can_decide, DecideFn&& decide) {
        gp::PoseAdmit v = gp::PoseAdmit::Admit;
        if (find(page_key, v)) return v;
        if (!can_decide) return gp::PoseAdmit::Admit;
        v = decide();
        set(page_key, v);
        return v;
    }
    size_t size() const noexcept { return m_.size(); }
private:
    std::unordered_map<uint64_t, gp::PoseAdmit> m_;
    uint64_t gen_ = 0ULL, seq_ = 0ULL;
};

// E82 pose hygiene (canonical design Section 4.2): one pose's admission against a pool (PagePool or GpuPlaybackEngine).
// A known pose that can no longer grow leaves whole before it is demoted.
template <typename PoolT>
inline gp::PoseAdmit admit_pose_against(PoolT& pool, uint64_t page_key, uint32_t need, bool frozen) noexcept {
    gp::PoseAdmitIn in{};
    in.known     = pool.pose_known(page_key);
    in.frozen    = frozen;
    in.need      = need;
    in.free_room = pool.pose_free_room();
    in.evictable = pool.pose_evictable_slots(page_key);
    in.pose_cap  = pool.pose_cap_slots();
    const gp::PoseAdmit v = gp::decide_pose_admit(in);
    if (v == gp::PoseAdmit::Demote && in.known) pool.evict_pose(page_key);
    return v;
}

// E82 Pillar 3 (canonical design Section 5.2): window tiles of a pose surface that are not resident but that CSP already
// rendered and left clean for this (content_gen, tile_write_seq). Returns their bounding tile rect (false = none).
template <typename SrcT, typename ResidentFn>
inline bool collect_recommit_tiles(const gp::SurfaceDesc& sd, const gp::ViewWindow& win, const SrcT& src, ResidentFn&& resident,
                                   int32_t& bx0, int32_t& by0, int32_t& bx1, int32_t& by1) noexcept {
    bx0 = by0 = INT32_MAX; bx1 = by1 = INT32_MIN;
    if (!sd.is_pose_keyed()) return false;
    int32_t tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
    if (!gp::lazy_surface_tile_rect(sd, win, tx0, ty0, tx1, ty1)) return false;
    for (int32_t ty = ty0; ty < ty1; ++ty) {
        for (int32_t tx = tx0; tx < tx1; ++tx) {
            const gp::TileXY t{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
            if (!sd.tile_occupied_at_lod(win.lod.k, tx, ty) || resident(sd, win.lod, t)) continue;
            if (!src.is_ensured(sd.stable_key, win.lod.k, t) || !src.lazy_tile_clean_pub(sd, win.lod.k, t)) continue;
            bx0 = std::min(bx0, tx); by0 = std::min(by0, ty); bx1 = std::max(bx1, tx + 1); by1 = std::max(by1, ty + 1);
        }
    }
    return bx1 > bx0 && by1 > by0;
}

// ============================================================================
// Live Telemetry Snapshot for Engine 82
// ============================================================================

struct GpuPlaybackTelemetry {
    std::atomic<uint64_t> play_starts_seen{0};
    std::atomic<uint64_t> play_starts_armed{0};
    std::atomic<uint64_t> play_starts_prerender_bypassed{0};
    std::atomic<uint64_t> frames_rendered{0};
    std::atomic<uint64_t> frames_fallback{0};
    std::atomic<uint64_t> navigator_skips{0};
    std::atomic<uint64_t> same_frame_reuses{0};
    std::atomic<uint64_t> subset_reuses{0};
    std::atomic<uint64_t> interactive_scrub_frames{0};
    std::atomic<uint64_t> interactive_pan_frames{0};
    std::atomic<uint64_t> interactive_brush_frames{0};
    std::atomic<uint64_t> async_preplan_kicks{0};
    std::atomic<uint64_t> async_preplan_hits{0};
    std::atomic<uint64_t> surface_cache_hits{0};
    std::atomic<uint32_t> reuse_miss_mask{0};
    std::atomic<uint64_t> tiles_dispatched{0};
    std::atomic<uint64_t> tiles_skipped{0};
    std::atomic<uint64_t> tiles_uploaded{0};
    std::atomic<uint64_t> tiles_deferred{0};
    std::atomic<uint64_t> prefix_memo_hits{0};
    std::atomic<uint64_t> folder_memo_hits{0};
    std::atomic<uint64_t> occluded_ops{0};
    std::atomic<uint64_t> resample_jobs{0};
    std::atomic<uint64_t> last_ttff_us{0};
    std::atomic<uint64_t> last_scene_us{0};
    std::atomic<uint64_t> last_plan_us{0};
    std::atomic<uint64_t> last_upload_us{0};
    std::atomic<uint64_t> last_dispatch_us{0};
    std::atomic<uint64_t> last_total_us{0};
    std::atomic<uint64_t> vram_bytes{0};
    std::atomic<uint32_t> last_reject_mask{0};
    std::atomic<uint32_t> last_lod{0};
    std::atomic<uint32_t> last_layers_total{0};
    std::atomic<uint32_t> last_layers_visible{0};
    std::atomic<uint32_t> last_frame_ops{0};
    std::atomic<uint32_t> last_phase{0};
    std::atomic<uint32_t> init_fail_step{0};
    // Engine 82 lowering seam (gp_lower.hpp): bit (1 << Rung) per accepted layer of the last scene,
    // and duplicate mask slots dropped by I-MASK-UNIQ.
    std::atomic<uint32_t> gp_rung_mask{0};
    std::atomic<uint64_t> gp_mask_dup_total{0};
    // Engine 82 PR 1B: VramLedger (I-VRAM-ORDER) + FrameWindow (I-WINDOW) + view features.
    std::atomic<uint64_t> gp_vram_ledger_bytes{0};    // live + fence-pending + presenter bytes charged
    std::atomic<uint64_t> gp_vram_frame_bytes{0};     // live FrameWindow allocation
    std::atomic<uint64_t> gp_vram_lut_bytes{0};       // LutBank + ProofLut reservation
    std::atomic<uint64_t> gp_vram_residue{0};         // engine bytes not yet fence-retired (0 after release)
    std::atomic<uint64_t> gp_vram_presenter_bytes{0}; // presenter mirror/swapchain bytes (reported at arm)
    std::atomic<uint64_t> gp_vram_arena_headroom{0};
    std::atomic<uint64_t> gp_budget_refusals{0};      // BudgetTooSmall -> Stock
    std::atomic<uint64_t> gp_window_shifts{0};        // FrameWindow origin moved on the same allocation
    std::atomic<uint64_t> gp_window_reallocs{0};      // allocation grew (zoom-in to a finer LOD)
    std::atomic<uint64_t> gp_window_refusals{0};      // visible area + apron above the reserved capacity
    std::atomic<uint64_t> gp_pool_exhausted_frames{0};
    std::atomic<uint64_t> gp_memo_exhausted_frames{0};
    std::atomic<uint32_t> gp_hint_y_strips{1};
    std::atomic<uint64_t> gp_blank_white_frames{0};
    std::atomic<uint64_t> gp_hidpi_frames{0};
    std::atomic<uint64_t> gp_large_canvas_frames{0};
    std::atomic<uint32_t> gp_lod_capped{0};           // last frame: composite LOD reduced by the P1-15 cap
    std::atomic<uint64_t> gp_scrub_preview_lod_frames{0}; // frames rendered at coarser Scrub preview LOD (lod_k > view_mip)
    std::atomic<uint64_t> gp_scrub_refines{0};            // paused / released scrub re-invalidated for a crisp LOD-0 frame
    std::atomic<uint64_t> gp_scrub_preplan_skips{0};      // UI-thread pre-plans skipped while an LMB ruler scrub is held
    // Engine 82 PR 1C: CspSandbox lazy materialization (I-LAZY-OCC / I-MAT-INVAL / I-SEH-LATCH).
    std::atomic<uint64_t> gp_mat_tiles_total{0};      // Stale tiles materialized via EnsureRendered/EnsureMask
    std::atomic<uint64_t> gp_mat_deferred_total{0};   // Stale tiles deferred (budget / refusal) to the next frame
    std::atomic<uint64_t> gp_mat_us_last{0};          // last materialize pass (UI thread)
    std::atomic<uint64_t> gp_mat_calls_total{0};      // CSP callee invocations
    std::atomic<uint64_t> gp_mat_refusals_total{0};   // passes refused (UI TID / epoch table / renderer)
    std::atomic<uint64_t> gp_mat_epoch_bumps{0};      // TileEntry epochs bumped after materialize
    std::atomic<uint64_t> gp_lazy_frames{0};          // frames with >= 1 CspLazy layer
    std::atomic<uint64_t> gp_lazy_clean_frames{0};    // ... whose lazy tiles were all clean (0 CSP calls)
    std::atomic<uint32_t> gp_lazy_layers_last{0};
    std::atomic<uint32_t> gp_sandbox_tripped{0};      // 1 = I-SEH-LATCH tripped (Lazy features forced to Stock)
    // PR 4: materialize-ahead (static CspLazy layers of inactive cels) + projective keyframes.
    std::atomic<uint64_t> gp_ahead_kicks_total{0};    // gated kicks (playback, clean frame)
    std::atomic<uint64_t> gp_ahead_calls_total{0};    // EnsureRendered micro-batches actually run
    std::atomic<uint64_t> gp_ahead_backoffs_total{0}; // kicks that overran kAheadCapUs (-> backoff)
    std::atomic<uint32_t> gp_ahead_us_last{0};        // UI time of the last micro-batch
    std::atomic<uint32_t> gp_ahead_skip_last{0};      // gp::AheadSkip of the last kick
    std::atomic<uint32_t> gp_ahead_cands_last{0};     // candidates in the last scene
    std::atomic<uint32_t> gp_homog_layers_last{0};    // XformKind::Homography layers in the last scene
    std::atomic<uint32_t> gp_mask_renderer_ok{0};     // 1 = EnsureMask renderer latched and == [CanvasViewRenderer+8]
    // Engine 82 PR 2A: certified 1D / Luma tonal-correction LUTs (OpCode::Adjust).
    std::atomic<uint64_t> gp_lut_bakes_total{0};       // full classify + certify probe runs
    std::atomic<uint64_t> gp_lut_rebakes_total{0};     // bakes triggered by a failed exact ramp recheck (I-LUT-EXACT-INVAL)
    std::atomic<uint64_t> gp_lut_rechecks_total{0};    // exact 256-step ramp + sentinel rechecks
    std::atomic<uint64_t> gp_lut_uncertified_total{0}; // correction layers left on Stock (3D / spatial / alpha / probe / slot)
    std::atomic<uint64_t> gp_lut_frames{0};            // frames with >= 1 lowered correction layer
    std::atomic<uint64_t> gp_lut_probe_us_last{0};     // last UI-thread resolve pass (all correction layers)
    std::atomic<uint32_t> gp_lut_layers_last{0};
    std::atomic<uint32_t> gp_lut_slots_live{0};
    std::atomic<uint32_t> gp_lut_last_reject{0};       // gp::AdjustVerdict of the last rejected layer
    std::atomic<uint64_t> gp_lut_uploads{0};           // LutBank rows uploaded to the GPU atlas
    // Engine 82 PR 2B: tetrahedral 3D LUTs + Color Profile Proofing (vp_ps_).
    std::atomic<uint64_t> gp_lut3d_bakes_total{0};     // 3D correction bakes (18^3, then 52^3 when > 1 LSB)
    std::atomic<uint64_t> gp_lut3d_uncert_total{0};    // 3D corrections left on Stock (> 2 LSB)
    std::atomic<uint32_t> gp_lut3d_layers_last{0};     // layers lowered through a 3D LUT (last resolve)
    std::atomic<uint32_t> gp_lut3d_slots_live{0};
    std::atomic<uint32_t> gp_proof_active{0};          // 1 = Gate G5 C1 proof predicate true on the main view
    std::atomic<uint32_t> gp_proof_state{0};           // gp::ProofVerdict of the last paint
    std::atomic<uint64_t> gp_proof_bakes_total{0};     // 52^3 proof LUT bakes started
    std::atomic<uint64_t> gp_proof_uncert_total{0};    // proof LUTs that failed certification (CMYK -> Stock)
    std::atomic<uint64_t> gp_proof_frames{0};          // E82 frames presented with the proof LUT
    std::atomic<uint64_t> gp_proof_rebakes_total{0};   // sentinel recheck / key change -> re-bake
    std::atomic<uint32_t> gp_proof_max_err{0};         // certification max error (LSB) of the last bake
    std::atomic<uint64_t> gp_proof_probe_us_last{0};   // last UI-thread proof step (bake chunk / recheck)
    // Engine 82 PR 3B: ProxyFx leaf layer effects (CompositeLayerFx -> transient scratch -> PagePool).
    std::atomic<uint64_t> gp_proxy_fx_tiles_total{0};     // tiles rendered through CompositeLayerFx and uploaded
    std::atomic<uint64_t> gp_proxy_fx_rerenders_total{0}; // same tile re-rendered for a new TileIdentity(ProxyFx)
    std::atomic<uint64_t> gp_proxy_fx_us_last{0};         // last UI-thread ProxyFx materialize pass
    std::atomic<uint32_t> gp_proxy_scratch_tiles_live{0}; // scratch tiles still backed after ReleaseTile (expect 0)
    std::atomic<uint64_t> gp_proxy_fx_hits_total{0};      // PagePool-first hits (zero CSP calls)
    std::atomic<uint64_t> gp_proxy_fx_deferred_total{0};  // misses left for the next paint (that paint went Stock)
    std::atomic<uint32_t> gp_proxy_fx_layers_last{0};
    std::atomic<uint32_t> gp_proxy_fx_reject_last{0};     // gp::FxProxyReject of the last Stock effect layer
    // Separate Play-start rejection latch so subsequent pan/zoom frames never overwrite why Play fell back.
    std::atomic<uint32_t> last_play_reject_mask{0};
    std::atomic<uint32_t> last_play_reject_branch{0};
    std::atomic<uint32_t> last_play_reject_feature{0xFFu};
    std::atomic<uint32_t> last_play_reject_flags{0};
    std::atomic<uint32_t> last_play_reject_cb50_rva{0};
    std::atomic<uint32_t> last_play_reject_depth{0};
    std::atomic<uint32_t> last_play_reject_fmt{0};
    std::atomic<uint32_t> last_play_reject_cz{0};
    std::atomic<uint64_t> settle_detaches_clean{0};
    std::atomic<uint64_t> settle_detaches_timeout{0};
    std::atomic<uint64_t> settle_detaches_fallback{0};
    std::atomic<uint64_t> settle_partial_skips{0};
    static constexpr uint32_t kMaxSessionFrames = 512u;
    std::atomic<uint32_t> session_frame_count{0};
    uint32_t session_total_us[kMaxSessionFrames]{};
    uint32_t session_scene_us[kMaxSessionFrames]{};
    uint32_t session_plan_us[kMaxSessionFrames]{};
    uint32_t session_upload_us[kMaxSessionFrames]{};
    uint32_t session_dispatch_us[kMaxSessionFrames]{};
    // M4: memo slots (pinned + required) the last finished frame needed (appended at the end; internal).
    std::atomic<uint32_t> gp_memo_need_last{0};
    // E82 pose-keyed 3D cache (appended at the end; internal). Logged as the `e82_pose3d:` stats line.
    std::atomic<uint32_t> gp_pose_layers_last{0};      // pose-keyed 3D layers in the last scene
    std::atomic<uint32_t> gp_pose_mode_frame_last{0};  // ... keyed per timeline frame
    std::atomic<uint32_t> gp_pose_mode_xf_last{0};     // ... keyed by the ancestor 0x0834 transform hash
    std::atomic<uint64_t> gp_pose_hit_frames{0};       // frames whose pose layers were all VRAM-resident (0 CSP calls)
    std::atomic<uint64_t> gp_pose_miss_frames{0};      // frames that had to EnsureRendered >= 1 pose tile
    std::atomic<uint64_t> gp_pose_tiles_hit{0};
    std::atomic<uint64_t> gp_pose_tiles_commit{0};     // pose tiles uploaded after EnsureRendered
    std::atomic<uint64_t> gp_pose_tiles_uniform{0};    // ... of which uniform / empty (zero VRAM)
    std::atomic<uint32_t> gp_pose_poses_live{0};
    std::atomic<uint32_t> gp_pose_slots_live{0};
    std::atomic<uint32_t> gp_pose_slots_cap{0};
    std::atomic<uint64_t> gp_pose_evictions{0};
    std::atomic<uint32_t> gp_pose_frozen{0};           // 1 = thrash guard froze pose admission
    std::atomic<uint64_t> gp_pose_commit_fail{0};
    std::atomic<uint64_t> gp_pose_key_drift{0};        // pose key changed across EnsureRendered (nothing committed)
    std::atomic<uint64_t> gp_pose_audit_ok{0};
    std::atomic<uint64_t> gp_pose_audit_bad{0};
    std::atomic<uint64_t> gp_pose_bypass{0};           // builds where the live-edit bypass forced the always-ensure path
    std::atomic<uint64_t> gp_pose_salt{1};
    std::atomic<uint64_t> gp_converge_posts{0};        // follow-up InvalidateRects for held-still deferred/missing frames
    std::atomic<uint64_t> gp_converge_capped{0};       // gestures that hit the convergence retry cap
    std::atomic<uint64_t> gp_incomplete_frames{0};     // first try had missing / old tiles
    std::atomic<uint64_t> gp_incomplete_finished{0};   // ... completed in the same paint
    std::atomic<uint64_t> gp_incomplete_fallbacks{0};  // ... or handed to the CPU
    std::atomic<uint32_t> gp_incomplete_last{0};       // why (1 stale, 2 missing, 4 read, 8 deferred, 16 render)
    std::atomic<uint64_t> gp_present_fails{0};         // GPU frame rendered but not shown -> CPU repaint
    std::atomic<uint32_t> gp_selftest_state{0};        // 0 = not run, 1 = passed, 2 = failed, 3 = could not run
    std::atomic<uint32_t> gp_selftest_us{0};
    std::atomic<uint32_t> gp_selftest_bad{0};
    std::atomic<uint32_t> gp_selftest_max{0};
    // E82 pose hygiene + duplicate paints (canonical design Sections 4 / 5; appended at the end; internal).
    std::atomic<uint64_t> gp_pose_demotes{0};          // poses refused before any CSP call (kPoseRejNoRoom)
    std::atomic<uint64_t> gp_pose_rollbacks{0};        // new poses removed whole after a partial commit
    std::atomic<uint64_t> gp_pose_recommits{0};        // pose tiles re-committed from CSP's clean tiles without OpenGL
    std::atomic<uint64_t> gp_final_reuses{0};          // duplicate paints served by last_rendered_final_
    std::atomic<uint32_t> gp_pose_dir_ok{1};           // I-POSE-WHOLE checked on the UI thread after each pose frame
    // E82 canonical 3D (canonical design Section 3.8). Logged as the `e82_canon3d:` stats line.
    std::atomic<uint32_t> gp_canon_layers_last{0};
    std::atomic<uint32_t> gp_canon_spaces{0};
    std::atomic<uint32_t> gp_canon_slots{0};
    std::atomic<uint64_t> gp_canon_frames_hit{0};
    std::atomic<uint64_t> gp_canon_frames_strip{0};
    std::atomic<uint64_t> gp_canon_frames_full{0};
    std::atomic<uint64_t> gp_canon_frames_stock{0};
    std::atomic<uint64_t> gp_canon_tiles_er{0};
    std::atomic<uint64_t> gp_canon_commit_rects{0};
    std::atomic<uint32_t> gp_canon_snap_state{0};      // gp::CanonSnapState of the last canonical layer
    std::atomic<uint64_t> gp_canon_snap_calls{0};
    std::atomic<uint64_t> gp_canon_inval{0};
    std::atomic<uint64_t> gp_canon_disp_int{0};
    std::atomic<uint64_t> gp_canon_disp_frac{0};
    std::atomic<uint64_t> gp_canon_audit_ok{0};
    std::atomic<uint64_t> gp_canon_audit_bad{0};
    std::atomic<uint64_t> gp_canon_sentinel_bad{0};
    std::atomic<uint32_t> gp_canon_last_reject{0};     // bit (1 << CanonReject) of the last build
    std::atomic<uint32_t> gp_canon_latched{0};
    std::atomic<int64_t>  gp_canon_t_x_milli{0};       // last canonical layer: t (Level-0 px * 1000)
    std::atomic<int64_t>  gp_canon_t_y_milli{0};
    std::atomic<int32_t>  gp_canon_d_x{0};
    std::atomic<int32_t>  gp_canon_d_y{0};
    std::atomic<int32_t>  gp_canon_r_x_milli{0};
    std::atomic<int32_t>  gp_canon_r_y_milli{0};
    std::atomic<int32_t>  gp_canon_cache_ox{0};
    std::atomic<int32_t>  gp_canon_cache_oy{0};
    std::atomic<uint64_t> gp_canon_commit_fail{0};     // canonical rects that found no slot (PagePool)
    std::atomic<uint64_t> gp_canon_refresh_fail{0};    // CSP cache moved under a canonical call
    std::atomic<uint64_t> gp_canon_cam_hits{0};        // camera translations shifted by Cam3DExtract2DSimilarity
    // E82 CPU-bottleneck / VRAM pass (appended at the end; internal to one DLL generation).
    std::atomic<uint64_t> gp_canon_probes{0};          // camera-seam self-tests run
    std::atomic<uint64_t> gp_canon_probe_waits{0};     // paints that found no clean textured tile to probe
    std::atomic<uint64_t> gp_canon_raw_calls{0};       // Render3D calls seen under a phase-locked render
    std::atomic<uint32_t> gp_canon_us_last{0};         // canonical strip pass of the last paint (us)
    std::atomic<uint64_t> gp_canon_audit_inconclusive{0}; // flat / transparent / 1D overlaps (never latch)
    std::atomic<uint64_t> gp_canon_audit_isolated{0};  // single failed audits that dropped the space without a latch
    std::atomic<uint64_t> gp_auto_budget_bytes{0};     // last auto (or explicit) Engine 82 VRAM budget
    std::atomic<uint32_t> gp_auto_budget_gpu_sized{0}; // 1 = GPU-sized (dedicated-VRAM exemption hook live)
    std::atomic<uint32_t> gp_gpu_us_last{0};           // D3D11 timestamp: GPU time of the frame read back last
    std::atomic<uint32_t> gp_gpu_us_avg{0};            // ... moving average (1/8)
    std::atomic<uint64_t> gp_gpu_query_frames{0};      // timestamp sets read back
    std::atomic<uint64_t> gp_gpu_query_skips{0};       // sets not ready / disjoint (never waited on)
    std::atomic<uint64_t> gp_staged_tiles{0};          // tiles uploaded through the staging batch (CopySubresourceRegion)
    std::atomic<uint64_t> gp_staged_batches{0};
    std::atomic<uint64_t> gp_staged_fallbacks{0};      // batches that fell back to UpdateSubresource
    std::atomic<uint64_t> gp_hash_skips{0};            // lazy tiles whose content hash matched the resident page
    std::atomic<uint64_t> gp_memo_ephemeral_recycled{0}; // resample memo slots reused without evicting a persistent memo
    std::atomic<uint64_t> gp_vram_staging_bytes{0};    // CPU-side staging bytes (never exempted from PrivateUsage)
    std::atomic<uint64_t> gp_pose_unfreezes{0};        // thrash guard reset because the pose cap grew
    std::atomic<uint32_t> gp_canon_cap_slots{0};       // dedicated canonical 3D slot cap
    // Cel-flip PlaybackLease lifecycle diagnostics (internal).
    std::atomic<uint64_t> settle_keydown_defers{0};
    std::atomic<uint64_t> settle_clip_rejects{0};
    std::atomic<uint64_t> settle_vblank_waits{0};
    std::atomic<uint64_t> settle_vblank_ok{0};
    std::atomic<uint64_t> settle_vblank_fail{0};
    std::atomic<uint64_t> settle_latch_ok{0};
    std::atomic<uint64_t> settle_latch_cancelled{0};
    std::atomic<uint64_t> set_frame_valid{0};
    std::atomic<uint64_t> set_frame_invalid{0};
    std::atomic<uint64_t> lease_reentry_wipes{0};
    std::atomic<uint64_t> lease_reentry_preserved{0};
    std::atomic<uint64_t> lease_drop_age{0};
    std::atomic<uint64_t> lease_drop_gate{0};
    std::atomic<uint64_t> lease_drop_present{0};
    std::atomic<uint64_t> lease_drop_nonpaint{0};
    std::atomic<uint64_t> gp_tile_read_failures{0};
    std::atomic<uint64_t> gp_leaf_skips{0};
    std::atomic<uint64_t> settle_tail_reengage_blocked{0};
    std::atomic<uint64_t> brush_down_lease_settles{0};
    std::atomic<uint64_t> pan_brush_commit_defers{0};
    std::atomic<uint64_t> diag_settle_scope_moved{0};
    std::atomic<uint64_t> diag_settle_ceiling{0};
    std::atomic<uint64_t> diag_settle_ms_max{0};
    std::atomic<uint64_t> diag_settle_mip_stale{0};
    std::atomic<uint64_t> diag_mip_lk4{0};
    std::atomic<uint64_t> diag_uw_tlrf_doc{0};
    std::atomic<uint64_t> diag_rp_xform_changed{0};
    std::atomic<uint64_t> diag_rw_fallback{0};
    std::atomic<uint64_t> diag_e71_complex_bypass{0};
    std::atomic<uint64_t> diag_settle_stale_wpre{0};
    std::atomic<uint64_t> diag_settle_blit_rend0{0};
    std::atomic<uint64_t> diag_settle_m6_mismatch{0};
    std::atomic<uint64_t> diag_settle_reinv_in_paint{0};
    std::atomic<uint64_t> diag_settle_inv_bypass{0};
    std::atomic<uint64_t> diag_settle_pwwin_inv_fail{0};
    std::atomic<uint64_t> diag_settle_to_no_paint{0};
    std::atomic<uint64_t> diag_settle_scope_abort_deferred{0};
    std::atomic<uint64_t> diag_settle_sync_early{0};
    std::atomic<uint64_t> diag_settle_e71_forced_full{0};
    std::atomic<uint64_t> diag_brush_burst_cancel{0};
    std::atomic<uint64_t> diag_settle_stale_nosample{0};
    std::atomic<uint64_t> diag_settle_to_clip_reject{0};
};

// ============================================================================
// CSP Tile Data Source (Lock-Free Identity + Worker AVX2 Pack & Box Downsample)
// ============================================================================

class CspTileDataSource final : public gp::TileDataSource {
public:
    // Box-downsample one 256x256 alpha-only (abpp=1, rbpp=0) Level-0 tile into a (256>>lk)^2 block.
    // L0 packs alpha-only tiles as 0x00FFFFFF | (A << 24), so the coarser LOD keeps white RGB and the
    // rounded box-mean alpha: L1 == box(L0) exactly. The packed RGB is never composited: PR 1E lowers every
    // alpha-only layer through OpCode::Colorize (src_alpha), which replaces it with sub_color.
    static void downsample_mono_alpha_block(
        const uint8_t* a_plane,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint32_t*      dst_sub,
        uint32_t       dst_stride_px
    ) noexcept {
        for (int32_t oy = 0; oy < sub; ++oy) {
            const int32_t sy0 = oy * step;
            uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
            for (int32_t ox = 0; ox < sub; ++ox) {
                const int32_t sx0 = ox * step;
                uint32_t sa = 0u;
                for (int32_t ky = 0; ky < step; ++ky) {
                    const uint8_t* ar = a_plane + static_cast<size_t>(sy0 + ky) * 256u + sx0;
                    for (int32_t kx = 0; kx < step; ++kx) sa += ar[kx];
                }
                const uint32_t oa = (sa + half_area) / area;
                drow[ox] = 0x00FFFFFFu | (std::min<uint32_t>(oa, 255u) << 24);
            }
        }
    }

    // Unpack one 256-pixel MSB-first 1-bit row (32 bytes -> 256 bytes, CSP Unpack1bit 0x1434D21B0:
    // pixel x is bit (7 - (x & 7)) of row32[x >> 3], 0 -> 0x00, 1 -> 0xFF).
    static inline void unpack_1bit_plane_row(const uint8_t* row32, uint8_t* dst256) noexcept {
        for (int32_t bx = 0; bx < 32; ++bx) {
            const uint8_t b = row32[bx];
            uint8_t* d = dst256 + bx * 8;
            if (b == 0u) {
                std::memset(d, 0, 8u);
            } else if (b == 0xFFu) {
                std::memset(d, 0xFF, 8u);
            } else {
                d[0] = (b & 0x80u) ? 0xFFu : 0x00u;
                d[1] = (b & 0x40u) ? 0xFFu : 0x00u;
                d[2] = (b & 0x20u) ? 0xFFu : 0x00u;
                d[3] = (b & 0x10u) ? 0xFFu : 0x00u;
                d[4] = (b & 0x08u) ? 0xFFu : 0x00u;
                d[5] = (b & 0x04u) ? 0xFFu : 0x00u;
                d[6] = (b & 0x02u) ? 0xFFu : 0x00u;
                d[7] = (b & 0x01u) ? 0xFFu : 0x00u;
            }
        }
    }

    // Unpack one 256x256 1-bit alpha-only (fmt=0x01, abpp=1, rbpp=0, bit1=1) tile into straight BGRA:
    // 0x00FFFFFF | (A << 24), matching 8-bit alpha-only (PR 1E) so Colorize (src_alpha) replaces RGB.
    static void pack_1bit_alpha_tile(const uint8_t* raw_a, uint32_t* dst_bgra, uint32_t dst_stride_px) noexcept {
        for (int32_t y = 0; y < 256; ++y) {
            const uint8_t* sr = raw_a + static_cast<size_t>(y) * 32u;
            uint32_t* dr = dst_bgra + static_cast<size_t>(y) * dst_stride_px;
            for (int32_t bx = 0; bx < 32; ++bx) {
                const uint8_t b = sr[bx];
                uint32_t* d = dr + bx * 8;
                if (b == 0u) {
                    for (int32_t k = 0; k < 8; ++k) d[k] = 0x00FFFFFFu;
                } else if (b == 0xFFu) {
                    for (int32_t k = 0; k < 8; ++k) d[k] = 0xFFFFFFFFu;
                } else {
                    d[0] = (b & 0x80u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[1] = (b & 0x40u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[2] = (b & 0x20u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[3] = (b & 0x10u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[4] = (b & 0x08u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[5] = (b & 0x04u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[6] = (b & 0x02u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    d[7] = (b & 0x01u) ? 0xFFFFFFFFu : 0x00FFFFFFu;
                }
            }
        }
    }

    // Unpack one 256x256 1-bit gray+alpha (fmt=0x11, abpp=1, rbpp=1, bit1=1) tile into straight BGRA:
    // alpha plane at raw+0 (8192 B), gray plane at raw+8192 (8192 B, CSP PWOffscreenFormat::Init 0x1434D23A0).
    static void pack_1bit_gray_alpha_tile(const uint8_t* raw_ag, uint32_t* dst_bgra, uint32_t dst_stride_px) noexcept {
        const uint8_t* raw_g = raw_ag + 8192u;
        for (int32_t y = 0; y < 256; ++y) {
            const uint8_t* sa = raw_ag + static_cast<size_t>(y) * 32u;
            const uint8_t* sg = raw_g  + static_cast<size_t>(y) * 32u;
            uint32_t* dr = dst_bgra + static_cast<size_t>(y) * dst_stride_px;
            for (int32_t bx = 0; bx < 32; ++bx) {
                const uint8_t ba = sa[bx];
                const uint8_t bg = sg[bx];
                uint32_t* d = dr + bx * 8;
                for (int32_t k = 0; k < 8; ++k) {
                    const uint8_t m = static_cast<uint8_t>(0x80u >> k);
                    const uint32_t a = (ba & m) ? 0xFF000000u : 0u;
                    const uint32_t g = (bg & m) ? 0x00FFFFFFu : 0u;
                    d[k] = a | g;
                }
            }
        }
    }

    // Box-downsample one 256x256 1-bit alpha-only (abpp=1, rbpp=0, bit1=1) Level-0 tile into (256>>lk)^2.
    // Bit-identical to unpacking 1-bit -> 8-bit and calling downsample_mono_alpha_block().
    static void downsample_1bit_mono_alpha_block(
        const uint8_t* raw_a,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint32_t*      dst_sub,
        uint32_t       dst_stride_px
    ) noexcept {
        for (int32_t oy = 0; oy < sub; ++oy) {
            const int32_t sy0 = oy * step;
            uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
            for (int32_t ox = 0; ox < sub; ++ox) {
                const int32_t sx0 = ox * step;
                uint32_t cnt_a = 0u;
                for (int32_t ky = 0; ky < step; ++ky) {
                    const uint8_t* ar = raw_a + static_cast<size_t>(sy0 + ky) * 32u;
                    for (int32_t kx = 0; kx < step; ++kx) {
                        const int32_t sx = sx0 + kx;
                        cnt_a += (ar[sx >> 3] >> (7 - (sx & 7))) & 1u;
                    }
                }
                const uint32_t oa = (cnt_a * 255u + half_area) / area;
                drow[ox] = 0x00FFFFFFu | (std::min<uint32_t>(oa, 255u) << 24);
            }
        }
    }

    // Box-downsample one 256x256 1-bit gray+alpha (abpp=1, rbpp=1, bit1=1) Level-0 tile into (256>>lk)^2.
    // Bit-identical to unpacking 1-bit -> 8-bit and running the premultiplied gray box filter.
    static void downsample_1bit_gray_alpha_block(
        const uint8_t* raw_ag,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint32_t*      dst_sub,
        uint32_t       dst_stride_px
    ) noexcept {
        const uint8_t* raw_g = raw_ag + 8192u;
        for (int32_t oy = 0; oy < sub; ++oy) {
            const int32_t sy0 = oy * step;
            uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
            for (int32_t ox = 0; ox < sub; ++ox) {
                const int32_t sx0 = ox * step;
                uint32_t cnt_a = 0u, cnt_ag = 0u;
                for (int32_t ky = 0; ky < step; ++ky) {
                    const uint8_t* ar = raw_ag + static_cast<size_t>(sy0 + ky) * 32u;
                    const uint8_t* gr = raw_g  + static_cast<size_t>(sy0 + ky) * 32u;
                    for (int32_t kx = 0; kx < step; ++kx) {
                        const int32_t sx = sx0 + kx;
                        const int32_t bi = sx >> 3;
                        const int32_t sh = 7 - (sx & 7);
                        const uint32_t a = (ar[bi] >> sh) & 1u;
                        cnt_a  += a;
                        cnt_ag += a & ((gr[bi] >> sh) & 1u);
                    }
                }
                if (cnt_a == 0u) {
                    drow[ox] = 0u;
                } else {
                    const uint32_t sa = cnt_a * 255u;
                    const uint32_t sg = cnt_ag * 65025u;
                    const uint32_t oa = (sa + half_area) / area;
                    const uint32_t og = std::min<uint32_t>(255u, (sg + (sa >> 1)) / sa);
                    drow[ox] = og | (og << 8) | (og << 16) | (oa << 24);
                }
            }
        }
    }

    // Box-downsample one 256x256 1-bit binary mask (abpp=1, bit1=1) Level-0 tile into (256>>lk)^2.
    static void downsample_1bit_mask_block(
        const uint8_t* raw_a,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint8_t*       dst_sub,
        uint32_t       dst_stride
    ) noexcept {
        for (int32_t oy = 0; oy < sub; ++oy) {
            const int32_t sy0 = oy * step;
            uint8_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride;
            for (int32_t ox = 0; ox < sub; ++ox) {
                const int32_t sx0 = ox * step;
                uint32_t cnt_a = 0u;
                for (int32_t ky = 0; ky < step; ++ky) {
                    const uint8_t* ar = raw_a + static_cast<size_t>(sy0 + ky) * 32u;
                    for (int32_t kx = 0; kx < step; ++kx) {
                        const int32_t sx = sx0 + kx;
                        cnt_a += (ar[sx >> 3] >> (7 - (sx & 7))) & 1u;
                    }
                }
                drow[ox] = static_cast<uint8_t>((cnt_a * 255u + half_area) / area);
            }
        }
    }

    using TeLockReadFn   = const uint8_t*(__fastcall*)(void*);
    using TeUnlockReadFn = void(__fastcall*)(void*);

    void bind(TeLockReadFn fn_lock, TeUnlockReadFn fn_unlock, const GpuTileEpochTable* epoch_tbl) noexcept {
        fn_te_lock_read_   = fn_lock;
        fn_te_unlock_read_ = fn_unlock;
        epoch_tbl_         = epoch_tbl;
    }

    // ---- E82 pose cache (Section 4.6 / 4.14) ----
    // Residency probe of a pose tile in PagePool (UI thread, quiet pool). Unbound (headless) = always Stale.
    using PoseResidentFn = bool (*)(void* ctx, const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile);
    void bind_pose_probe(PoseResidentFn fn, void* ctx) noexcept { pose_probe_ = fn; pose_probe_ctx_ = ctx; }
    // Audit (Section 4.8): forces every tile of that surface Stale for this paint (0 = none).
    void set_pose_audit(uint64_t stable_key_or_zero) noexcept { pose_audit_key_ = stable_key_or_zero; }
    uint64_t pose_audit_key() const noexcept { return pose_audit_key_; }

    // 128-bit content hash of one packed pose tile (uniform tiles hash their colour, never their memory).
    static gp::ContentKey pose_content_hash(const uint32_t* px, const gp::TileReadMeta& meta) noexcept {
        gp::ContentKey k{};
        if (meta.all_empty || meta.uniform || !px) {
            const uint64_t c = meta.all_empty ? 0ULL : static_cast<uint64_t>(meta.uniform_bgra);
            k.lo = smix64(0x504F5345554E4946ULL ^ c ^ (meta.all_empty ? 0x100000000ULL : 0ULL));
            k.hi = smix64(k.lo ^ 0x9E3779B97F4A7C15ULL);
        } else {
            uint64_t a0 = 0x243F6A8885A308D3ULL, a1 = 0x13198A2E03707344ULL;
            uint64_t a2 = 0xA4093822299F31D0ULL, a3 = 0x082EFA98EC4E6C89ULL;
            const uint64_t* w = reinterpret_cast<const uint64_t*>(px);
            for (size_t i = 0u; i < 32768u; i += 4u) {
                a0 = ((a0 ^ w[i + 0u]) * 0x9E3779B97F4A7C15ULL); a0 = (a0 << 31) | (a0 >> 33);
                a1 = ((a1 ^ w[i + 1u]) * 0xBF58476D1CE4E5B9ULL); a1 = (a1 << 29) | (a1 >> 35);
                a2 = ((a2 ^ w[i + 2u]) * 0x94D049BB133111EBULL); a2 = (a2 << 27) | (a2 >> 37);
                a3 = ((a3 ^ w[i + 3u]) * 0xD6E8FEB86659FD93ULL); a3 = (a3 << 33) | (a3 >> 31);
            }
            k.lo = smix64(a0 ^ smix64(a1 ^ 0x504F5345ULL));
            k.hi = smix64(a2 ^ smix64(a3 ^ 0x50495853ULL));
        }
        if (k.empty()) k.lo = 1ULL;
        return k;
    }

    // I-POSE-NATIVE: one pose tile straight after EnsureRendered, read from the LOD that was ensured and only from
    // a clean native tile (never a Level-0 downsample: Level 0 may hold another frame). A clean unallocated tile
    // (tb == 0) is the default fill / empty without reading pixels (zero VRAM). Returns false when the tile is not
    // clean yet (retried next frame) or cannot be read.
    bool read_pose_tile_after_ensure(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst_bgra,
                                     gp::TileReadMeta& out_meta, gp::ContentKey& out_content) noexcept {
        if (!sd.is_pose_keyed()) { out_meta = gp::TileReadMeta{}; out_content = gp::ContentKey{}; return false; }
        return read_lazy_tile_after_ensure(sd, lod, tile, dst_bgra, out_meta, &out_content, true);
    }

    // Shared body (pose tiles and canonical strips): one clean native tile of a lazy surface at the ensured LOD, packed
    // into dst_bgra (256 x 256). want_hash = false skips the 128-bit content hash (canonical strips never hash).
    // E82 debug counters (headless tests: Z4 counts pack / hash work of a demoted pose).
    static inline std::atomic<uint64_t> s_dbg_pack_calls{0};
    static inline std::atomic<uint64_t> s_dbg_hash_calls{0};
    bool read_lazy_tile_after_ensure(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst_bgra,
                                     gp::TileReadMeta& out_meta, gp::ContentKey* out_content, bool want_hash) noexcept {
        out_meta = gp::TileReadMeta{};
        if (out_content) *out_content = gp::ContentKey{};
        if (!sd.is_lazy() || sd.is_mask || !dst_bgra || tile.x < 0 || tile.y < 0) return false;
        const uint8_t lk = lod.k;
        if (lk >= sd.num_levels || !sd.levels[lk].valid || sd.levels[lk].offscreen == nullptr) return false;
        int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) return false;
        out_meta.id = sd.is_pose_keyed() ? gp::pose_tile_identity(sd, lod, tile) : gp::TileIdentity{};
        bool fill_only = (tile.x >= tx_n || tile.y >= ty_n); // outside the native grid: no pixels exist there
        const uint8_t* te = nullptr;
        if (!fill_only) {
            te = te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u;
            uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
            if (!read_te_header_seh(te, tb, ctrl, sig, clean) || !clean) return false;
            fill_only = (tb == 0u);
        }
        if (fill_only) {
            const uint32_t fill = (sd.def_fill != 0u) ? ((static_cast<uint32_t>(sd.def_fill) << 24) | 0x00FFFFFFu) : 0u;
            fill_bgra_256(dst_bgra, 256u, fill);
            out_meta.uniform      = true;
            out_meta.uniform_bgra = fill;
            out_meta.all_empty    = (sd.def_fill == 0u);
            out_meta.all_opaque   = (sd.def_fill == 255u);
        } else {
            if (!fn_te_lock_read_ || !fn_te_unlock_read_) return false;
            s_dbg_pack_calls.fetch_add(1, std::memory_order_relaxed);
            if (!pack_single_color_tile_seh(te, abpp, rbpp, bit1, dst_bgra, 256u)) return false;
            gp::analyze_bgra_tile_facts(dst_bgra, 256u, out_meta.all_empty, out_meta.uniform, out_meta.uniform_bgra,
                                        out_meta.all_opaque);
        }
        if (want_hash && out_content) {
            s_dbg_hash_calls.fetch_add(1, std::memory_order_relaxed);
            *out_content = pose_content_hash(dst_bgra, out_meta);
        }
        return true;
    }

    // Native level tile clean (no Level-0 downsample fallback): canonical strips only read CSP-rendered native tiles.
    bool native_tile_clean(const gp::SurfaceDesc& sd, uint8_t lk, gp::TileXY tile) const noexcept {
        if (lk >= sd.num_levels || !sd.levels[lk].valid || !sd.levels[lk].offscreen) return false;
        bool clean = false;
        return te_clean_at_seh(sd.levels[lk].offscreen, tile.x, tile.y, clean) && clean;
    }
    // I-POSE-ADMIT: the tile's TileEntry holds a tile block at the native level (header read only, no packing).
    bool lazy_tile_has_block(const gp::SurfaceDesc& sd, uint8_t lk, gp::TileXY tile) const noexcept {
        if (lk >= sd.num_levels || !sd.levels[lk].valid || !sd.levels[lk].offscreen || tile.x < 0 || tile.y < 0) return true;
        int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) return true;
        if (tile.x >= tx_n || tile.y >= ty_n) return false;
        uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
        if (!read_te_header_seh(te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u, tb, ctrl, sig, clean)) return true;
        return tb != 0u;
    }
    // Pillar 3: lazy_tile_clean for the renderer (re-commit of ensured pose tiles, last_rendered_final_).
    bool lazy_tile_clean_pub(const gp::SurfaceDesc& sd, uint8_t lk, gp::TileXY tile) const noexcept { return lazy_tile_clean(sd, lk, tile); }
    uint64_t mip_l0_stale_rejects() const noexcept { return mip_l0_stale_rejects_.load(std::memory_order_relaxed); }
    uint64_t mip_lk4_checks() const noexcept { return mip_lk4_checks_.load(std::memory_order_relaxed); }
    uint64_t mip_evict_rejects() const noexcept { return mip_evict_rejects_.load(std::memory_order_relaxed); }

    static bool read_offscreen_grid_seh(
        const void*     off_ptr,
        int32_t&        out_w,
        int32_t&        out_h,
        int32_t&        out_tx,
        int32_t&        out_ty,
        int32_t&        out_abpp,
        int32_t&        out_rbpp,
        int32_t&        out_bit1,
        int32_t&        out_def_fill,
        const uint8_t*& out_te_beg,
        size_t&         out_n_tiles
    ) noexcept {
        out_w = out_h = out_tx = out_ty = out_abpp = out_rbpp = out_bit1 = out_def_fill = 0;
        out_te_beg = nullptr;
        out_n_tiles = 0u;
        if (!off_ptr) return false;
        __try {
            const auto* off = reinterpret_cast<const uint8_t*>(off_ptr);
            const int32_t w    = *reinterpret_cast<const int32_t*>(off + 0x60);
            const int32_t h    = *reinterpret_cast<const int32_t*>(off + 0x64);
            const int32_t tx   = *reinterpret_cast<const int32_t*>(off + 0x90);
            const int32_t ty   = *reinterpret_cast<const int32_t*>(off + 0x94);
            const int32_t ab   = *reinterpret_cast<const int32_t*>(off + 0x9C);
            const int32_t rb   = *reinterpret_cast<const int32_t*>(off + 0xA0);
            const int32_t tw   = *reinterpret_cast<const int32_t*>(off + 0xC0);
            const int32_t th   = *reinterpret_cast<const int32_t*>(off + 0xC4);
            const int32_t wsh  = *reinterpret_cast<const int32_t*>(off + 0xC8);
            const int32_t hsh  = *reinterpret_cast<const int32_t*>(off + 0xCC);
            const int32_t bit1 = *reinterpret_cast<const int32_t*>(off + 0xD0);
            const int32_t df   = *reinterpret_cast<const int32_t*>(off + 0xD8);
            const auto*   tb   = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
            const auto*   te   = *reinterpret_cast<const uint8_t* const*>(off + 0x108);
            if (w <= 0 || h <= 0 || tx <= 0 || ty <= 0 || tw != 256 || th != 256 || wsh != 8 || hsh != 8) {
                return false;
            }
            if (!tb || te < tb) return false;
            const size_t bytes = static_cast<size_t>(te - tb);
            if ((bytes % 0x48u) != 0u) return false;
            const size_t nt = bytes / 0x48u;
            if (nt < static_cast<size_t>(tx) * static_cast<size_t>(ty)) return false;
            out_w = w; out_h = h; out_tx = tx; out_ty = ty;
            out_abpp = ab; out_rbpp = rb; out_bit1 = bit1; out_def_fill = df;
            out_te_beg = tb; out_n_tiles = nt;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_te_header_seh(
        const uint8_t* te,
        uintptr_t&     out_tb,
        uintptr_t&     out_ctrl,
        uint32_t&      out_sig,
        bool&          out_clean
    ) noexcept {
        out_tb = 0u; out_ctrl = 0u; out_sig = 0u; out_clean = false;
        if (!te) return false;
        __try {
            out_tb   = *reinterpret_cast<const uintptr_t*>(te + 0x38);
            out_ctrl = *reinterpret_cast<const uintptr_t*>(te + 0x40);
            const uint32_t flg = *reinterpret_cast<const uint32_t*>(te + 0x08);
            const uint32_t uni = *reinterpret_cast<const uint32_t*>(te + 0x14);
            const uint32_t rev = *reinterpret_cast<const uint32_t*>(te + 0x30);
            out_sig   = flg ^ (uni * 2654435761u) ^ rev;
            out_clean = csp_tile_entry_is_clean(te);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, gp::TileIdentity& out_id) const noexcept override {
        if (sd.is_canon()) {
            // E82 canonical 3D: synthetic identity, never a TileEntry (pixels live only in PagePool).
            out_id = gp::TileIdentity{};
            out_id.tb_ptr     = static_cast<uintptr_t>(sd.stable_key);
            out_id.tb_ctrl    = static_cast<uintptr_t>(0x43414E4F4E334431ULL); // "CANON3D1"
            out_id.epoch      = (static_cast<uint64_t>(lod.k) << 40) ^ (static_cast<uint64_t>(static_cast<uint16_t>(tile.y)) << 16) ^
                                static_cast<uint64_t>(static_cast<uint16_t>(tile.x));
            out_id.format_sig = sd.levels[0].format_sig ^ 0x43414E4Eu;
            return tile.x >= 0 && tile.y >= 0;
        }
        if (sd.is_pose_keyed()) {
            // E82 pose cache (I-POSE-ID): synthetic identity, reads no TileEntry; true when logically occupied.
            out_id = gp::pose_tile_identity(sd, lod, tile);
            return tile.x >= 0 && tile.y >= 0 && sd.tile_occupied_at_lod(lod.k, tile.x, tile.y);
        }
        if (sd.is_proxy_fx()) {
            // PR 3B: TileIdentity(ProxyFx) over the source tiles within tile (+) halo (lock-free, zero CSP calls).
            out_id = gp::TileIdentity{};
            if (!sd.fx_src_desc) return false;
            return gp::proxy_fx_tile_identity(sd, *sd.fx_src_desc, lod, tile,
                [this](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t, gp::TileIdentity& id) noexcept {
                    return peek_identity_impl(s, l, t, id);
                }, out_id);
        }
        return peek_identity_impl(sd, lod, tile, out_id);
    }

    bool peek_mask_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, gp::TileIdentity& out_id) const noexcept override {
        return peek_identity_impl(sd, lod, tile, out_id);
    }

    // ---- PR 1C: CspLazy residency (I-LAZY-OCC) ----
    // Ready ONLY when every TileEntry backing the tile is clean (PWOffscreen::IsTileValid: empty dirty rect
    // AND [te+0x14] bit 28) at ANY LOD -> lock-free, zero CSP calls for clean static 3D/vector/text tiles.
    // kLazyAlwaysEnsure caches (keyframed / animated 3D) are additionally Stale until EnsureRendered ran
    // for the current (content_gen, tile_write_seq) covering THIS (stable_key, lod, tile) — never
    // trusting a whole-layer bit across LOD switches or newly panned-in tiles.
    gp::TileState tile_state(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile) const noexcept override {
        if (sd.is_pose_keyed()) {
            // E82 pose cache: one state machine (Section 4.6) plus I-ENSURE-ONCE (canonical design 5.1): a tile CSP already
            // rendered and left clean for this (content_gen, tile_write_seq) has nothing to materialize.
            if (tile.x < 0 || tile.y < 0 || !sd.tile_occupied_at_lod(lod.k, tile.x, tile.y)) return gp::TileState::Absent;
            if (pose_audit_key_ != 0ULL && pose_audit_key_ == sd.stable_key) return gp::TileState::Stale;
            if (pose_probe_ && pose_probe_(pose_probe_ctx_, sd, lod, tile)) return gp::TileState::Ready;
            if (is_ensured(sd.stable_key, lod.k, tile) && lazy_tile_clean(sd, lod.k, tile)) return gp::TileState::Ready;
            return gp::TileState::Stale;
        }
        if (!sd.is_lazy()) return gp::TileDataSource::tile_state(sd, lod, tile);
        if (tile.x < 0 || tile.y < 0 || !sd.tile_occupied_at_lod(lod.k, tile.x, tile.y)) return gp::TileState::Absent;
        if ((sd.lazy_flags & gp::kLazyAlwaysEnsure) != 0u && !is_ensured(sd.stable_key, lod.k, tile)) return gp::TileState::Stale;
        return lazy_tile_clean(sd, lod.k, tile) ? gp::TileState::Ready : gp::TileState::Stale;
    }

    // UI thread only (between wait_preplan_done() and the next kick_async_preplan()).
    void begin_mat_frame(uint64_t content_gen, uint64_t tile_write_seq = 0ULL) noexcept {
        if (content_gen == 0ULL || content_gen != ensured_gen_ ||
            (tile_write_seq != 0ULL && tile_write_seq != ensured_tile_seq_)) {
            ensured_rects_.clear();
            ensured_gen_      = content_gen;
            ensured_tile_seq_ = tile_write_seq;
        }
    }
    void mark_ensured(uint64_t stable_key, uint8_t lod_k, int32_t tx0, int32_t ty0, int32_t tx1, int32_t ty1) noexcept {
        if (tx1 <= tx0 || ty1 <= ty0) return;
        for (const auto& r : ensured_rects_) {
            if (r.key == stable_key && r.lod == lod_k &&
                r.tx0 <= tx0 && r.ty0 <= ty0 && r.tx1 >= tx1 && r.ty1 >= ty1) {
                return;
            }
        }
        if (ensured_rects_.size() >= 4096u) return;
        try {
            ensured_rects_.push_back(EnsuredRect{ stable_key, lod_k, tx0, ty0, tx1, ty1 });
        } catch (...) {}
    }
    // Wildcard overload (used by unit tests that ensure a whole surface).
    void mark_ensured(uint64_t stable_key) noexcept {
        mark_ensured(stable_key, 0xFFu, INT32_MIN / 2, INT32_MIN / 2, INT32_MAX / 2, INT32_MAX / 2);
    }
    bool is_ensured(uint64_t stable_key, uint8_t lod_k, gp::TileXY tile) const noexcept {
        if (ensured_gen_ == 0ULL) return false;
        for (const auto& r : ensured_rects_) {
            if (r.key != stable_key) continue;
            if (r.lod != 0xFFu && r.lod != lod_k) continue;
            if (tile.x >= r.tx0 && tile.x < r.tx1 && tile.y >= r.ty0 && tile.y < r.ty1) return true;
        }
        return false;
    }
    bool is_ensured(uint64_t stable_key) const noexcept {
        if (ensured_gen_ == 0ULL) return false;
        for (const auto& r : ensured_rects_) {
            if (r.key == stable_key) return true;
        }
        return false;
    }
    void clear_mat_state() noexcept {
        ensured_rects_.clear();
        ensured_rects_.shrink_to_fit();
        ensured_gen_      = 0ULL;
        ensured_tile_seq_ = 0ULL;
        mat_rr_cursor_    = 0u;
        mat_ctx_          = MatContext{};
    }

    struct MatContext {
        gp::CspSandbox*         sandbox       = nullptr;
        const gp::FrameScene*   scene         = nullptr;
        const gp::SurfaceTable* surfaces      = nullptr;
        void*                   mask_renderer = nullptr;
        uint32_t                budget_us     = 2000u;
    };
    void set_mat_context(const MatContext& ctx) noexcept { mat_ctx_ = ctx; }

    // I-UI-TOKEN / I-UI-ORDER: coalesced, budgeted EnsureRendered / EnsureMask through CspSandbox.
    gp::MaterializeResult materialize(const gp::UiThreadToken& ui, std::span<const gp::MaterializeReq> reqs) noexcept override {
        if (!mat_ctx_.sandbox || !mat_ctx_.scene || !mat_ctx_.surfaces) {
            gp::MaterializeResult r{};
            r.ok = false; r.refused = true;
            r.tiles_deferred = static_cast<uint32_t>(reqs.size());
            return r;
        }
        static const int64_t s_freq = []() noexcept { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return (f.QuadPart > 0) ? f.QuadPart : 10000000LL; }();
        auto now_us = []() noexcept -> uint64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
            return static_cast<uint64_t>((q.QuadPart * 1000000LL) / s_freq);
        };
        return gp::run_lazy_materialize(ui, *mat_ctx_.scene, *mat_ctx_.surfaces, reqs, *mat_ctx_.sandbox,
                                        mat_ctx_.mask_renderer, mat_ctx_.budget_us, now_us, &mat_rr_cursor_);
    }

    // I-MAT-INVAL: bump the epoch of every TileEntry at level k >= start_k under a touched tile rect.
    // For kLazyAlwaysEnsure (3D) layers, EnsureRendered(..., t.lod.k) writes ONLY mip level t.lod.k
    // (coarser levels k > t.lod.k may downsample from it; finer levels k < t.lod.k are untouched).
    // For non-always-ensure lazy layers (vector/text/gradient), conservatively bump all levels 0..num_levels-1.
    static uint32_t bump_touched_epochs(const gp::SurfaceDesc& sd, const gp::MaterializeResult::Touched& t, GpuTileEpochTable* tbl) noexcept {
        if (!tbl || sd.num_levels == 0u) return 0u;
        uint32_t n = 0u;
        const bool always_ensure = (sd.lazy_flags & gp::kLazyAlwaysEnsure) != 0u;
        const uint8_t start_k = (always_ensure && t.lod.k < sd.num_levels) ? t.lod.k : 0u;
        for (uint8_t k = start_k; k < sd.num_levels; ++k) {
            const gp::SurfaceLevelInfo& li = sd.levels[k];
            if (!li.valid || !li.te_beg || li.tiles_x <= 0 || li.tiles_y <= 0) continue;
            // touched rect at t.lod -> level k tiles (conservative cover)
            const int32_t s = static_cast<int32_t>(t.lod.k) - static_cast<int32_t>(k);
            int32_t x0, y0, x1, y1;
            if (s >= 0) { x0 = t.tx0 << s; y0 = t.ty0 << s; x1 = t.tx1 << s; y1 = t.ty1 << s; }
            else        { x0 = t.tx0 >> -s; y0 = t.ty0 >> -s; x1 = ((t.tx1 - 1) >> -s) + 1; y1 = ((t.ty1 - 1) >> -s) + 1; }
            x0 = std::clamp<int32_t>(x0, 0, li.tiles_x); x1 = std::clamp<int32_t>(x1, x0, li.tiles_x);
            y0 = std::clamp<int32_t>(y0, 0, li.tiles_y); y1 = std::clamp<int32_t>(y1, y0, li.tiles_y);
            for (int32_t y = y0; y < y1; ++y) {
                for (int32_t x = x0; x < x1; ++x) {
                    tbl->bump(li.te_beg + static_cast<size_t>(y * li.tiles_x + x) * 0x48u,
                              /*record_write_seq=*/(k == t.lod.k));
                    ++n;
                }
            }
        }
        return n;
    }

    bool read_color_tile(
        const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile,
        uint32_t* dst_bgra, uint32_t dst_stride_px,
        gp::TileReadMeta& out_meta
    ) noexcept override {
        out_meta = gp::TileReadMeta{};
        // PR 3B: ProxyFx pixels come only from the UI-thread CompositeLayerFx materialize (never streamed).
        if (sd.is_proxy_fx()) return false;
        // E82 pose cache (I-POSE-NOSTREAM): a worker can never attach another frame's pixels to a pose.
        if (sd.is_pose_keyed()) return false;
        // E82 canonical 3D: pixels exist only in PagePool (committed on the UI thread), never read from a CSP tile.
        if (sd.is_canon()) return false;
        if (!dst_bgra || dst_stride_px < 256u || !fn_te_lock_read_ || !fn_te_unlock_read_) return false;
        // Never upload un-materialized / dirty CspLazy tiles into VRAM (keep last resident page instead).
        if (sd.is_lazy() && tile_state(sd, lod, tile) != gp::TileState::Ready) return false;
        const uint8_t lk = lod.k;
        auto empty_tile = [&]() noexcept {
            fill_bgra_256(dst_bgra, dst_stride_px, 0u);
            out_meta.all_empty = true;
            out_meta.uniform = true;
            out_meta.uniform_bgra = 0u;
            return true;
        };
        // Fast Path 0 (the common streamed tile): the exact-LOD offscreen holds the tile. ONE live grid read and ONE
        // TileEntry header read build the identity AND feed the pack (peek_identity_impl + Fast Path 1 used to read
        // both twice per tile). Identical results: anything else falls through to the generic path below.
        if (tile.x >= 0 && tile.y >= 0 && lk < sd.num_levels && sd.levels[lk].valid && sd.levels[lk].offscreen != nullptr) {
            int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
            const uint8_t* te_beg = nullptr;
            size_t n_tiles = 0u;
            if (read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
                if (tile.x >= tx_n || tile.y >= ty_n) return empty_tile();
                const uint8_t* te = te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u;
                uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                if (read_te_header_seh(te, tb, ctrl, sig, clean) &&
                    (lk == 0u || (clean && tb != 0u && native_mip_fresh_vs_l0_seh(sd, lk, tile, te, true)))) {
                    if (tb == 0u && sd.def_fill == 0u) return empty_tile();
                    out_meta.id.te         = te;
                    out_meta.id.tb_ptr     = tb;
                    out_meta.id.tb_ctrl    = ctrl;
                    out_meta.id.epoch      = epoch_tbl_ ? epoch_tbl_->read(te) : 0ULL;
                    out_meta.id.format_sig = sig ^ sd.levels[lk].format_sig;
                    if (tb == 0u) {
                        const uint32_t fill = (static_cast<uint32_t>(sd.def_fill) << 24) | 0x00FFFFFFu;
                        fill_bgra_256(dst_bgra, dst_stride_px, fill);
                        out_meta.uniform      = true;
                        out_meta.uniform_bgra = fill;
                        out_meta.all_empty    = false;
                        out_meta.all_opaque   = (sd.def_fill == 255u);
                        return true;
                    }
                    if (pack_single_color_tile_seh(te, abpp, rbpp, bit1, dst_bgra, dst_stride_px)) {
                        gp::analyze_bgra_tile_facts(
                            dst_bgra, dst_stride_px,
                            out_meta.all_empty, out_meta.uniform, out_meta.uniform_bgra, out_meta.all_opaque
                        );
                        return true;
                    }
                    return false;
                }
            }
        }
        uint8_t ds_src = 0u;
        if (!peek_identity_impl(sd, lod, tile, out_meta.id, &ds_src)) return empty_tile();
        // Fast Path 1: Exact LOD offscreen exists and tile is clean (or lod == 0)
        if (lk < sd.num_levels && sd.levels[lk].valid && sd.levels[lk].offscreen != nullptr) {
            int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
            const uint8_t* te_beg = nullptr;
            size_t n_tiles = 0u;
            if (read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
                if (tile.x >= 0 && tile.y >= 0 && tile.x < tx_n && tile.y < ty_n) {
                    const uint8_t* te = te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u;
                    uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                    if (read_te_header_seh(te, tb, ctrl, sig, clean) &&
                        (lk == 0u || (clean && tb != 0u && native_mip_fresh_vs_l0_seh(sd, lk, tile, te, false)))) {
                        if (tb == 0u) {
                            const uint32_t fill = (sd.def_fill != 0u) ? ((static_cast<uint32_t>(sd.def_fill) << 24) | 0x00FFFFFFu) : 0u;
                            fill_bgra_256(dst_bgra, dst_stride_px, fill);
                            out_meta.uniform      = true;
                            out_meta.uniform_bgra = fill;
                            out_meta.all_empty    = (sd.def_fill == 0u);
                            out_meta.all_opaque   = (sd.def_fill == 255u);
                            return true;
                        }
                        if (pack_single_color_tile_seh(te, abpp, rbpp, bit1, dst_bgra, dst_stride_px)) {
                            gp::analyze_bgra_tile_facts(
                                dst_bgra, dst_stride_px,
                                out_meta.all_empty, out_meta.uniform, out_meta.uniform_bgra, out_meta.all_opaque
                            );
                            return true;
                        }
                        return false;
                    }
                }
            }
        }

        // Fast Path 2: lod > 0 and CSP's mip tile is dirty/unbuilt -> synthesize via premultiplied-alpha
        // box downsample directly from Level-0 tiles (skipping unallocated empty tiles in O(1)!)
        if (lk > 0u && lk <= gp::kMaxLod && sd.levels[0].valid && sd.levels[0].offscreen != nullptr) {
            if (!downsample_color_from_lvl0(sd, lk, tile, dst_bgra, dst_stride_px, ds_src)) {
                return false;
            }
            gp::analyze_bgra_tile_facts(
                dst_bgra, dst_stride_px,
                out_meta.all_empty, out_meta.uniform, out_meta.uniform_bgra, out_meta.all_opaque
            );
            return true;
        }
        return false;
    }

    bool read_mask_tile(
        const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile,
        uint8_t* dst_a8, uint32_t dst_stride,
        gp::MaskReadMeta& out_meta
    ) noexcept override {
        out_meta = gp::MaskReadMeta{};
        if (!dst_a8 || dst_stride < 256u || !fn_te_lock_read_ || !fn_te_unlock_read_) return false;
        // Never upload un-materialized / dirty CspLazy mask tiles into VRAM.
        if (sd.is_lazy() && tile_state(sd, lod, tile) != gp::TileState::Ready) return false;
        uint8_t ds_src = 0u;
        if (!peek_identity_impl(sd, lod, tile, out_meta.id, &ds_src)) {
            const uint8_t da = sd.def_fill;
            for (uint32_t y = 0u; y < 256u; ++y) std::memset(dst_a8 + static_cast<size_t>(y) * dst_stride, da, 256u);
            out_meta.uniform   = true;
            out_meta.uniform_a = da;
            return true;
        }

        const uint8_t lk = lod.k;
        if (lk < sd.num_levels && sd.levels[lk].valid && sd.levels[lk].offscreen != nullptr) {
            int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
            const uint8_t* te_beg = nullptr;
            size_t n_tiles = 0u;
            if (read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
                if (tile.x >= 0 && tile.y >= 0 && tile.x < tx_n && tile.y < ty_n) {
                    const uint8_t* te = te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u;
                    uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                    if (read_te_header_seh(te, tb, ctrl, sig, clean) &&
                        (lk == 0u || (clean && tb != 0u && native_mip_fresh_vs_l0_seh(sd, lk, tile, te, true)))) {
                        if (tb == 0u) {
                            const uint8_t da = sd.def_fill;
                            for (uint32_t y = 0u; y < 256u; ++y) std::memset(dst_a8 + static_cast<size_t>(y) * dst_stride, da, 256u);
                            out_meta.uniform   = true;
                            out_meta.uniform_a = da;
                            return true;
                        }
                        if (pack_single_mask_tile_seh(te, abpp, bit1, dst_a8, dst_stride)) {
                            gp::analyze_mask_tile_facts(dst_a8, dst_stride, out_meta.uniform, out_meta.uniform_a);
                            return true;
                        }
                        return false;
                    }
                }
            }
        }

        if (lk > 0u && lk <= gp::kMaxLod && sd.levels[0].valid && sd.levels[0].offscreen != nullptr) {
            if (!downsample_mask_from_lvl0(sd, lk, tile, dst_a8, dst_stride, ds_src)) {
                return false;
            }
            gp::analyze_mask_tile_facts(dst_a8, dst_stride, out_meta.uniform, out_meta.uniform_a);
            return true;
        }
        return false;
    }

private:
    static inline uint64_t smix64(uint64_t z) noexcept {
        z += 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    static void fill_bgra_256(uint32_t* dst, uint32_t stride_px, uint32_t v) noexcept {
        if (v == 0u) {
            for (uint32_t y = 0u; y < 256u; ++y) std::memset(dst + static_cast<size_t>(y) * stride_px, 0, 256u * 4u);
            return;
        }
        const __m256i vv = _mm256_set1_epi32(static_cast<int>(v));
        for (uint32_t y = 0u; y < 256u; ++y) {
            uint32_t* row = dst + static_cast<size_t>(y) * stride_px;
            for (uint32_t x = 0u; x < 256u; x += 8u) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(row + x), vv);
            }
        }
    }

    bool native_mip_fresh_vs_l0_seh(
        const gp::SurfaceDesc& sd,
        uint8_t                lk,
        gp::TileXY             tile,
        const uint8_t*         mip_te,
        bool                   count_reject
    ) const noexcept {
        if (lk == 0u || !epoch_tbl_ || !mip_te || !sd.levels[0].valid || !sd.levels[0].offscreen) return true;
        if (lk >= 4u) {
            mip_lk4_checks_.fetch_add(1ULL, std::memory_order_relaxed);
        }
        const uint64_t mip_seq = epoch_tbl_->read_write_seq(mip_te);
        int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(sd.levels[0].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
            return false;
        }
        const int32_t s = 1 << lk;
        const int32_t bx0 = tile.x * s;
        const int32_t by0 = tile.y * s;
        const int32_t bx1 = std::min<int32_t>(tx_n, bx0 + s);
        const int32_t by1 = std::min<int32_t>(ty_n, by0 + s);
        const int64_t span = static_cast<int64_t>(bx1 - bx0) * static_cast<int64_t>(by1 - by0);
        if (!should_check_l0_for_native_mip(lk, static_cast<int32_t>(std::min<int64_t>(span, INT32_MAX)))) {
            return false;
        }
        uint64_t max_child_seq = 0ULL;
        bool any_evicted = false;
        for (int32_t ly = by0; ly < by1; ++ly) {
            for (int32_t lx = bx0; lx < bx1; ++lx) {
                const uint8_t* child_te = te_beg + static_cast<size_t>(ly * tx_n + lx) * 0x48u;
                bool from_ev = false;
                const uint64_t cseq = epoch_tbl_->read_write_seq_or_evict(child_te, from_ev);
                if (from_ev) any_evicted = true;
                if (cseq > max_child_seq) max_child_seq = cseq;
            }
        }
        if (is_native_mip_write_seq_stale(mip_seq, max_child_seq)) {
            if (count_reject) {
                mip_l0_stale_rejects_.fetch_add(1, std::memory_order_relaxed);
                if (any_evicted) mip_evict_rejects_.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        return true;
    }

    // P1-15 / Issue #93: all 2x2 child tiles of `tile` at native level `src_k` must be clean AND
    // (if Level-0 has occupied pixels in that child) actually allocated (`tb != 0`) before that level
    // can feed a 2x box downsample instead of Level-0.
    bool children_clean_seh(const gp::SurfaceDesc& sd, uint8_t src_k, const void* lvl_off, int32_t cx0, int32_t cy0) const noexcept {
        int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(lvl_off, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) return false;
        for (int32_t y = cy0; y < cy0 + 2; ++y) {
            for (int32_t x = cx0; x < cx0 + 2; ++x) {
                if (x < 0 || y < 0 || x >= tx_n || y >= ty_n) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(y * tx_n + x) * 0x48u;
                uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                if (!read_te_header_seh(te, tb, ctrl, sig, clean)) return false;
                const bool occ = sd.tile_occupied_at_lod(src_k, x, y);
                if (!should_e82_child_tile_be_clean(clean, tb, occ)) return false;
                if (src_k >= 1u && !native_mip_fresh_vs_l0_seh(sd, src_k, gp::TileXY{ static_cast<int16_t>(x), static_cast<int16_t>(y) }, te, false)) {
                    return false;
                }
            }
        }
        return true;
    }

    uint8_t downsample_src_level(const gp::SurfaceDesc& sd, uint8_t lk, gp::TileXY tile) const noexcept {
        bool below_clean = false;
        if (lk >= 2u && static_cast<uint32_t>(lk - 1u) < sd.num_levels &&
            sd.levels[lk - 1u].valid && sd.levels[lk - 1u].offscreen != nullptr) {
            below_clean = children_clean_seh(sd, static_cast<uint8_t>(lk - 1u),
                                             sd.levels[lk - 1u].offscreen, tile.x * 2, tile.y * 2);
        }
        return gp::pick_downsample_source(lk, sd.num_levels, below_clean);
    }

    bool peek_identity_impl(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, gp::TileIdentity& out_id,
                            uint8_t* out_ds_src = nullptr) const noexcept {
        out_id = gp::TileIdentity{};
        if (out_ds_src) *out_ds_src = 0u;
        if (tile.x < 0 || tile.y < 0) return false;
        const uint8_t lk = lod.k;

        // 1. Check native LOD offscreen if present and clean
        if (lk < sd.num_levels && sd.levels[lk].valid && sd.levels[lk].offscreen != nullptr) {
            int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
            const uint8_t* te_beg = nullptr;
            size_t n_tiles = 0u;
            if (read_offscreen_grid_seh(sd.levels[lk].offscreen, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
                if (tile.x >= tx_n || tile.y >= ty_n) return false;
                const uint8_t* te = te_beg + static_cast<size_t>(tile.y * tx_n + tile.x) * 0x48u;
                uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                if (read_te_header_seh(te, tb, ctrl, sig, clean)) {
                    if (lk == 0u || (clean && tb != 0u && native_mip_fresh_vs_l0_seh(sd, lk, tile, te, false))) {
                        if (tb == 0u && sd.def_fill == 0u) return false;
                        out_id.te         = te;
                        out_id.tb_ptr     = tb;
                        out_id.tb_ctrl    = ctrl;
                        out_id.epoch      = epoch_tbl_ ? epoch_tbl_->read(te) : 0ULL;
                        out_id.format_sig = sig ^ sd.levels[lk].format_sig;
                        return true;
                    }
                }
            }
        }

        // 2. Fallback for lod > 0 when CSP mip tile is unbuilt/dirty: combine the children of the native
        //    level just below when it is clean (4 tiles, P1-15), else Level-0 children.
        if (lk > 0u && lk <= gp::kMaxLod && sd.levels[0].valid && sd.levels[0].offscreen != nullptr) {
            if (!sd.tile_occupied_at_lod(lk, tile.x, tile.y)) {
                return false;
            }
            const uint8_t src_k = downsample_src_level(sd, lk, tile);
            if (out_ds_src) *out_ds_src = src_k;
            int32_t w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df;
            const uint8_t* te_beg = nullptr;
            size_t n_tiles = 0u;
            if (!read_offscreen_grid_seh(sd.levels[src_k].offscreen, w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
                return false;
            }
            const int32_t s = 1 << (lk - src_k);
            const int32_t bx0 = tile.x * s;
            const int32_t by0 = tile.y * s;
            const int32_t bx1 = std::min<int32_t>(tx0_n, bx0 + s);
            const int32_t by1 = std::min<int32_t>(ty0_n, by0 + s);
            if (bx0 >= bx1 || by0 >= by1) return false;

            uint64_t h_tb   = 0x517CC1B727220A95ULL ^ (static_cast<uint64_t>(lk) << 56) ^ (static_cast<uint64_t>(src_k) << 48);
            uint64_t h_ctrl = 0x9E3779B97F4A7C15ULL ^ (static_cast<uint64_t>(static_cast<uint16_t>(tile.y)) << 16) ^ static_cast<uint16_t>(tile.x);
            uint64_t h_ep   = 0ULL;
            uint32_t h_sig  = sd.levels[src_k].format_sig ^ (static_cast<uint32_t>(lk) << 24) ^ (static_cast<uint32_t>(src_k) << 20);
            bool any_occ = (sd.def_fill != 0u);
            for (int32_t ly = by0; ly < by1; ++ly) {
                for (int32_t lx = bx0; lx < bx1; ++lx) {
                    if (!sd.tile_occupied_at_lod(src_k, lx, ly)) continue;
                    const uint8_t* te = te_beg + static_cast<size_t>(ly * tx0_n + lx) * 0x48u;
                    uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                    if (!read_te_header_seh(te, tb, ctrl, sig, clean)) return false;
                    if (tb == 0u) continue;
                    any_occ = true;
                    const uint64_t ep = epoch_tbl_ ? epoch_tbl_->read(te) : 0ULL;
                    const uint64_t pos_tag = (static_cast<uint64_t>(ly - by0) << 8) | static_cast<uint64_t>(lx - bx0);
                    h_tb   = smix64(h_tb ^ static_cast<uint64_t>(tb) ^ (pos_tag << 48));
                    h_ctrl = smix64(h_ctrl ^ static_cast<uint64_t>(ctrl) ^ pos_tag);
                    h_ep  += ep + (pos_tag + 1u);
                    h_sig ^= (sig * 2654435761u) ^ static_cast<uint32_t>(pos_tag);
                }
            }
            if (!any_occ) return false;
            out_id.te         = sd.levels[src_k].offscreen;
            out_id.tb_ptr     = static_cast<uintptr_t>(h_tb);
            out_id.tb_ctrl    = static_cast<uintptr_t>(h_ctrl);
            out_id.epoch      = h_ep;
            out_id.format_sig = h_sig;
            return true;
        }
        return false;
    }

    bool pack_single_color_tile_seh(
        const uint8_t* te,
        int32_t        abpp,
        int32_t        rbpp,
        int32_t        bit1,
        uint32_t*      dst_bgra,
        uint32_t       dst_stride_px
    ) const noexcept {
        __try {
            const uint8_t* raw = fn_te_lock_read_(const_cast<uint8_t*>(te));
            if (!raw) return false;
            if (bit1 == 1 && abpp == 1 && rbpp == 0) {
                pack_1bit_alpha_tile(raw, dst_bgra, dst_stride_px);
            } else if (bit1 == 1 && abpp == 1 && rbpp == 1) {
                pack_1bit_gray_alpha_tile(raw, dst_bgra, dst_stride_px);
            } else if (bit1 == 0 && abpp == 1 && rbpp == 4) {
                gpu_bicubic_pack_csp_tile_bgra32(
                    raw, 256, 1024, 65536, 4, 3,
                    reinterpret_cast<uint8_t*>(dst_bgra), dst_stride_px * 4u
                );
            } else if (bit1 == 0 && abpp == 0 && rbpp == 4) {
                const __m256i v_a = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
                for (int32_t y = 0; y < 256; ++y) {
                    const uint8_t* sr = raw + static_cast<size_t>(y) * 1024u;
                    uint32_t* dr = dst_bgra + static_cast<size_t>(y) * dst_stride_px;
                    for (int32_t x = 0; x < 256; x += 8) {
                        const __m256i bgrx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sr + x * 4));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dr + x), _mm256_or_si256(bgrx, v_a));
                    }
                }
            } else if (bit1 == 0 && abpp == 1 && rbpp == 1) {
                for (int32_t y = 0; y < 256; ++y) {
                    const uint8_t* sa = raw + static_cast<size_t>(y) * 256u;
                    const uint8_t* sg = raw + 65536u + static_cast<size_t>(y) * 256u;
                    uint32_t* dr = dst_bgra + static_cast<size_t>(y) * dst_stride_px;
                    for (int32_t x = 0; x < 256; ++x) {
                        const uint32_t g = sg[x];
                        dr[x] = g | (g << 8) | (g << 16) | (static_cast<uint32_t>(sa[x]) << 24);
                    }
                }
            } else if (bit1 == 0 && abpp == 1 && rbpp == 0) {
                gpu_bicubic_pack_csp_tile_bgra32(
                    raw, 256, 0, 0, 0, 0,
                    reinterpret_cast<uint8_t*>(dst_bgra), dst_stride_px * 4u
                );
            } else {
                fn_te_unlock_read_(const_cast<uint8_t*>(te));
                return false;
            }
            fn_te_unlock_read_(const_cast<uint8_t*>(te));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool pack_single_mask_tile_seh(
        const uint8_t* te,
        int32_t        abpp,
        int32_t        bit1,
        uint8_t*       dst_a8,
        uint32_t       dst_stride
    ) const noexcept {
        if (!is_e82_mask_format_supported(abpp, bit1)) return false;
        __try {
            const uint8_t* raw = fn_te_lock_read_(const_cast<uint8_t*>(te));
            if (!raw) return false;
            if (bit1 == 1) {
                for (int32_t y = 0; y < 256; ++y) {
                    unpack_1bit_plane_row(raw + static_cast<size_t>(y) * 32u, dst_a8 + static_cast<size_t>(y) * dst_stride);
                }
            } else {
                for (int32_t y = 0; y < 256; ++y) {
                    std::memcpy(dst_a8 + static_cast<size_t>(y) * dst_stride, raw + static_cast<size_t>(y) * 256u, 256u);
                }
            }
            fn_te_unlock_read_(const_cast<uint8_t*>(te));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Box-downsample a LOD `lk` tile from native level `src_k` (0, or lk - 1 when its children are clean).
    bool downsample_color_from_lvl0(
        const gp::SurfaceDesc& sd,
        uint8_t                lk,
        gp::TileXY             tile,
        uint32_t*              dst_bgra,
        uint32_t               dst_stride_px,
        uint8_t                src_k = 0u
    ) const noexcept {
        if (src_k >= lk || src_k >= sd.num_levels || !sd.levels[src_k].offscreen) src_k = 0u;
        int32_t w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(sd.levels[src_k].offscreen, w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
            return false;
        }
        const uint32_t def_fill_px = (sd.def_fill != 0u) ? ((static_cast<uint32_t>(sd.def_fill) << 24) | 0x00FFFFFFu) : 0u;
        fill_bgra_256(dst_bgra, dst_stride_px, def_fill_px);

        const int32_t step = 1 << (lk - src_k);
        const int32_t sub  = 256 >> (lk - src_k);
        if (sub <= 0) return false;

        const int32_t bx0 = tile.x * step;
        const int32_t by0 = tile.y * step;
        const int32_t bx1 = std::min<int32_t>(tx0_n, bx0 + step);
        const int32_t by1 = std::min<int32_t>(ty0_n, by0 + step);
        const uint32_t area = static_cast<uint32_t>(step * step);
        const uint32_t half_area = area >> 1;

        for (int32_t ly = by0; ly < by1; ++ly) {
            const int32_t dy_base = (ly - by0) * sub;
            for (int32_t lx = bx0; lx < bx1; ++lx) {
                if (!sd.tile_occupied_at_lod(src_k, lx, ly)) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(ly * tx0_n + lx) * 0x48u;
                uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                if (!read_te_header_seh(te, tb, ctrl, sig, clean) || tb == 0u) continue;
                const int32_t dx_base = (lx - bx0) * sub;
                if (!downsample_one_l0_color_tile_seh(
                        te, abpp, rbpp, bit1, step, sub, area, half_area,
                        dst_bgra + static_cast<size_t>(dy_base) * dst_stride_px + dx_base,
                        dst_stride_px
                    )) {
                    return false;
                }
            }
        }
        return true;
    }

    bool downsample_one_l0_color_tile_seh(
        const uint8_t* te,
        int32_t        abpp,
        int32_t        rbpp,
        int32_t        bit1,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint32_t*      dst_sub,
        uint32_t       dst_stride_px
    ) const noexcept {
        __try {
            const uint8_t* raw = fn_te_lock_read_(const_cast<uint8_t*>(te));
            if (!raw) return false;
            if (bit1 == 1 && abpp == 1 && rbpp == 0) {
                downsample_1bit_mono_alpha_block(raw, step, sub, area, half_area, dst_sub, dst_stride_px);
            } else if (bit1 == 1 && abpp == 1 && rbpp == 1) {
                downsample_1bit_gray_alpha_block(raw, step, sub, area, half_area, dst_sub, dst_stride_px);
            } else if (bit1 == 0 && abpp == 1 && rbpp == 4) {
                const uint8_t* a_plane   = raw;
                const uint8_t* rgb_plane = raw + 65536u;
                for (int32_t oy = 0; oy < sub; ++oy) {
                    const int32_t sy0 = oy * step;
                    uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
                    for (int32_t ox = 0; ox < sub; ++ox) {
                        const int32_t sx0 = ox * step;
                        uint32_t sa = 0u, sb = 0u, sg = 0u, sr = 0u;
                        for (int32_t ky = 0; ky < step; ++ky) {
                            const uint8_t* ar = a_plane + static_cast<size_t>(sy0 + ky) * 256u + sx0;
                            const uint8_t* rr = rgb_plane + static_cast<size_t>(sy0 + ky) * 1024u + static_cast<size_t>(sx0) * 4u;
                            for (int32_t kx = 0; kx < step; ++kx) {
                                const uint32_t a = ar[kx];
                                if (a == 0u) continue;
                                sa += a;
                                sb += static_cast<uint32_t>(rr[kx * 4 + 0]) * a;
                                sg += static_cast<uint32_t>(rr[kx * 4 + 1]) * a;
                                sr += static_cast<uint32_t>(rr[kx * 4 + 2]) * a;
                            }
                        }
                        if (sa == 0u) {
                            drow[ox] = 0u;
                        } else {
                            const uint32_t oa = (sa + half_area) / area;
                            if (oa == 0u) {
                                drow[ox] = 0u;
                            } else {
                                const uint32_t ha = sa >> 1;
                                const uint32_t ob = std::min<uint32_t>(255u, (sb + ha) / sa);
                                const uint32_t og = std::min<uint32_t>(255u, (sg + ha) / sa);
                                const uint32_t or_ = std::min<uint32_t>(255u, (sr + ha) / sa);
                                drow[ox] = ob | (og << 8) | (or_ << 16) | (oa << 24);
                            }
                        }
                    }
                }
            } else if (bit1 == 0 && abpp == 0 && rbpp == 4) {
                for (int32_t oy = 0; oy < sub; ++oy) {
                    const int32_t sy0 = oy * step;
                    uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
                    for (int32_t ox = 0; ox < sub; ++ox) {
                        const int32_t sx0 = ox * step;
                        uint32_t sb = 0u, sg = 0u, sr = 0u;
                        for (int32_t ky = 0; ky < step; ++ky) {
                            const uint8_t* rr = raw + static_cast<size_t>(sy0 + ky) * 1024u + static_cast<size_t>(sx0) * 4u;
                            for (int32_t kx = 0; kx < step; ++kx) {
                                sb += rr[kx * 4 + 0];
                                sg += rr[kx * 4 + 1];
                                sr += rr[kx * 4 + 2];
                            }
                        }
                        const uint32_t ob  = (sb + half_area) / area;
                        const uint32_t og  = (sg + half_area) / area;
                        const uint32_t or_ = (sr + half_area) / area;
                        drow[ox] = ob | (og << 8) | (or_ << 16) | 0xFF000000u;
                    }
                }
            } else if (bit1 == 0 && abpp == 1 && rbpp == 1) {
                const uint8_t* a_plane = raw;
                const uint8_t* g_plane = raw + 65536u;
                for (int32_t oy = 0; oy < sub; ++oy) {
                    const int32_t sy0 = oy * step;
                    uint32_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride_px;
                    for (int32_t ox = 0; ox < sub; ++ox) {
                        const int32_t sx0 = ox * step;
                        uint32_t sa = 0u, sg = 0u;
                        for (int32_t ky = 0; ky < step; ++ky) {
                            const uint8_t* ar = a_plane + static_cast<size_t>(sy0 + ky) * 256u + sx0;
                            const uint8_t* gr = g_plane + static_cast<size_t>(sy0 + ky) * 256u + sx0;
                            for (int32_t kx = 0; kx < step; ++kx) {
                                const uint32_t a = ar[kx];
                                sa += a;
                                sg += static_cast<uint32_t>(gr[kx]) * a;
                            }
                        }
                        if (sa == 0u) {
                            drow[ox] = 0u;
                        } else {
                            const uint32_t oa = (sa + half_area) / area;
                            const uint32_t og = std::min<uint32_t>(255u, (sg + (sa >> 1)) / sa);
                            drow[ox] = og | (og << 8) | (og << 16) | (oa << 24);
                        }
                    }
                }
            } else if (bit1 == 0 && abpp == 1 && rbpp == 0) {
                // Alpha-only / monochrome tile: matches pack_single_color_tile_seh (0x00FFFFFF | A << 24).
                downsample_mono_alpha_block(raw, step, sub, area, half_area, dst_sub, dst_stride_px);
            }
            fn_te_unlock_read_(const_cast<uint8_t*>(te));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool downsample_mask_from_lvl0(
        const gp::SurfaceDesc& sd,
        uint8_t                lk,
        gp::TileXY             tile,
        uint8_t*               dst_a8,
        uint32_t               dst_stride,
        uint8_t                src_k = 0u
    ) const noexcept {
        if (src_k >= lk || src_k >= sd.num_levels || !sd.levels[src_k].offscreen) src_k = 0u;
        int32_t w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(sd.levels[src_k].offscreen, w0, h0, tx0_n, ty0_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) {
            return false;
        }
        const uint8_t da = sd.def_fill;
        for (uint32_t y = 0u; y < 256u; ++y) std::memset(dst_a8 + static_cast<size_t>(y) * dst_stride, da, 256u);

        const int32_t step = 1 << (lk - src_k);
        const int32_t sub  = 256 >> (lk - src_k);
        if (sub <= 0) return false;
        const int32_t bx0 = tile.x * step;
        const int32_t by0 = tile.y * step;
        const int32_t bx1 = std::min<int32_t>(tx0_n, bx0 + step);
        const int32_t by1 = std::min<int32_t>(ty0_n, by0 + step);
        const uint32_t area = static_cast<uint32_t>(step * step);
        const uint32_t half_area = area >> 1;

        for (int32_t ly = by0; ly < by1; ++ly) {
            const int32_t dy_base = (ly - by0) * sub;
            for (int32_t lx = bx0; lx < bx1; ++lx) {
                if (!sd.tile_occupied_at_lod(src_k, lx, ly)) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(ly * tx0_n + lx) * 0x48u;
                uintptr_t tb = 0u, ctrl = 0u; uint32_t sig = 0u; bool clean = false;
                if (!read_te_header_seh(te, tb, ctrl, sig, clean) || tb == 0u) continue;
                if (!downsample_one_l0_mask_tile_seh(
                        te, bit1, step, sub, area, half_area,
                        dst_a8 + static_cast<size_t>(dy_base) * dst_stride + (lx - bx0) * sub,
                        dst_stride
                    )) {
                    return false;
                }
            }
        }
        return true;
    }

    bool downsample_one_l0_mask_tile_seh(
        const uint8_t* te,
        int32_t        bit1,
        int32_t        step,
        int32_t        sub,
        uint32_t       area,
        uint32_t       half_area,
        uint8_t*       dst_sub,
        uint32_t       dst_stride
    ) const noexcept {
        __try {
            const uint8_t* raw = fn_te_lock_read_(const_cast<uint8_t*>(te));
            if (!raw) return false;
            if (bit1 == 1) {
                downsample_1bit_mask_block(raw, step, sub, area, half_area, dst_sub, dst_stride);
            } else {
                for (int32_t oy = 0; oy < sub; ++oy) {
                    const int32_t sy0 = oy * step;
                    uint8_t* drow = dst_sub + static_cast<size_t>(oy) * dst_stride;
                    for (int32_t ox = 0; ox < sub; ++ox) {
                        const int32_t sx0 = ox * step;
                        uint32_t sa = 0u;
                        for (int32_t ky = 0; ky < step; ++ky) {
                            const uint8_t* ar = raw + static_cast<size_t>(sy0 + ky) * 256u + sx0;
                            for (int32_t kx = 0; kx < step; ++kx) sa += ar[kx];
                        }
                        drow[ox] = static_cast<uint8_t>((sa + half_area) / area);
                    }
                }
            }
            fn_te_unlock_read_(const_cast<uint8_t*>(te));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool te_clean_at_seh(const void* lvl_off, int32_t tx, int32_t ty, bool& out_clean) noexcept {
        out_clean = false;
        int32_t w, h, tx_n, ty_n, abpp, rbpp, bit1, df;
        const uint8_t* te_beg = nullptr;
        size_t n_tiles = 0u;
        if (!read_offscreen_grid_seh(lvl_off, w, h, tx_n, ty_n, abpp, rbpp, bit1, df, te_beg, n_tiles)) return false;
        if (tx < 0 || ty < 0 || tx >= tx_n || ty >= ty_n) { out_clean = true; return true; } // outside grid: nothing to render
        __try {
            out_clean = csp_tile_entry_is_clean(te_beg + static_cast<size_t>(ty * tx_n + tx) * 0x48u);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Native tile clean, or (LOD > 0) every Level-0 child inside logical occupancy clean so the
    // box-downsample fallback reads only rendered pixels.
    bool lazy_tile_clean(const gp::SurfaceDesc& sd, uint8_t lk, gp::TileXY tile) const noexcept {
        if (lk < sd.num_levels && sd.levels[lk].valid && sd.levels[lk].offscreen) {
            bool clean = false;
            if (!te_clean_at_seh(sd.levels[lk].offscreen, tile.x, tile.y, clean)) return false;
            if (clean || lk == 0u) return clean;
        }
        if (lk == 0u || !sd.levels[0].valid || !sd.levels[0].offscreen) return false;
        const int32_t s = 1 << lk;
        for (int32_t y = tile.y * s; y < tile.y * s + s; ++y) {
            for (int32_t x = tile.x * s; x < tile.x * s + s; ++x) {
                if (!sd.tile_occupied_at_lod(0u, x, y)) continue;
                bool clean = false;
                if (!te_clean_at_seh(sd.levels[0].offscreen, x, y, clean) || !clean) return false;
            }
        }
        return true;
    }

    TeLockReadFn             fn_te_lock_read_   = nullptr;
    TeUnlockReadFn           fn_te_unlock_read_ = nullptr;
    const GpuTileEpochTable* epoch_tbl_         = nullptr;
    mutable std::atomic<uint64_t> mip_l0_stale_rejects_{0};
    mutable std::atomic<uint64_t> mip_lk4_checks_{0};
    mutable std::atomic<uint64_t> mip_evict_rejects_{0};
    struct EnsuredRect {
        uint64_t key = 0ULL;
        uint8_t  lod = 0u;
        int32_t  tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
    };
    // PR 1C (UI thread writes only while no pre-plan worker runs; workers read):
    std::vector<EnsuredRect> ensured_rects_;
    uint64_t                 ensured_gen_       = 0ULL;
    uint64_t                 ensured_tile_seq_  = 0ULL;
    uint32_t                 mat_rr_cursor_     = 0u;
    MatContext               mat_ctx_{};
    PoseResidentFn           pose_probe_        = nullptr; // E82 pose cache (UI thread)
    void*                    pose_probe_ctx_    = nullptr;
    uint64_t                 pose_audit_key_    = 0ULL;
};

// ============================================================================
// CSP Scene Reader (Zero-Alloc SEH Walk of Live PWCanvasModel -> gp::FrameScene)
// ============================================================================

class CspSceneReader {
public:
    using Void1Fn        = void(__fastcall*)(void*);
    using Int1Fn         = int32_t(__fastcall*)(void*);
    using Int2Fn         = int32_t(__fastcall*)(void*, int32_t);
    using GetPropIntFn   = int32_t(__fastcall*)(void*, int32_t, int32_t*);
    using PwStrDataFn    = const wchar_t*(__fastcall*)(const void*); // PR 2B: PWString::GetData
    using GetPropPtrFn   = int32_t(__fastcall*)(void*, int32_t, void**);
    using GetPropSpFn    = int32_t(__fastcall*)(void*, int32_t, BoostSharedPtr*);
    using HasPropFn      = int32_t(__fastcall*)(void*, int32_t);
    using GetPropColorFn = int32_t(__fastcall*)(void*, int32_t, uint32_t*);
    using GetMipLevelFn  = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*, int32_t);
    using ComputeViewFn  = void*(__fastcall*)(void*, int32_t*, void*, const int32_t*);
    using ViewToCliFn    = void*(__fastcall*)(void*, int32_t*, void*, const int32_t*);

    void init() noexcept {
        fn_sp_dtor_        = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_is_passthrough_ = g_sym_table.helper_fn<Int1Fn>("PWLayer::IsPassthrough");
        fn_has_flag_       = g_sym_table.helper_fn<Int2Fn>("PWLayer::HasFlag");
        fn_get_prop_int_   = g_sym_table.helper_fn<GetPropIntFn>("PropBag::GetInt32");
        fn_get_prop_ptr_   = g_sym_table.helper_fn<GetPropPtrFn>("PWLayer::GetPropPtr");
        fn_get_prop_cb20_  = g_sym_table.helper_fn<GetPropPtrFn>("PWLayer::GetPropCb20");
        fn_get_prop_sp_    = g_sym_table.helper_fn<GetPropSpFn>("PWLayer::GetPropSp");
        fn_has_prop_       = g_sym_table.helper_fn<HasPropFn>("PWLayer::HasProp");
        fn_get_prop_color_ = g_sym_table.helper_fn<GetPropColorFn>("PropBag::GetColor");
        fn_get_def_alpha_  = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetDefaultAlpha");
        fn_get_mip_lvl_    = g_sym_table.helper_fn<GetMipLevelFn>("CanvasMipChain::GetLevel");
        fn_comp_vr_        = g_sym_table.helper_fn<ComputeViewFn>("CanvasViewRenderer::ComputeViewRect");
        fn_v2c_rc_         = g_sym_table.helper_fn<ViewToCliFn>("CanvasViewRenderer::ViewToClientRect");
        paper_cb20_        = g_sym_table.helper_fn<const void*>("Paper::Cb20");
        layer_fx_cb50_     = g_sym_table.helper_fn<const void*>("LayerEffect::Cb50");
        correction_cb20_   = g_sym_table.helper_fn<const void*>("Correction::Cb20");
        fn_get_layer_prop_int_ = g_sym_table.helper_fn<GetPropIntFn>("PWLayer::GetPropInt");
        fn_pwstr_data_     = g_sym_table.helper_fn<PwStrDataFn>("PWString::GetData");
        exe_base_          = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        fx_info_vtbl_      = reinterpret_cast<uintptr_t>(g_sym_table.vtable_ptr("PWLayerEffectInfo")); // PR 3B
        pose_pf_           = pose3d::PropFns::from_symbols(); // E82 pose cache (independent of E38 / E51)
    }

    // ---- E82 pose cache (Section 4.14). Set by the renderer before each build_scene (UI thread); both builds of
    // one paint use the same context. ----
    struct PoseCtx {
        bool     enabled          = false;
        bool     playing          = false;
        bool     bypass_live_edit = false;
        uint64_t frame_bits       = Timeline3DState::kNoFrame; // raw (decide_pose_key canonicalizes)
        uint64_t edit_epoch_3d    = 0ULL;
        uint64_t pose_salt        = 0ULL;
        const std::unordered_map<uint64_t, uint64_t>* last_good = nullptr; // stable_key -> page_key
        // E82 pose hygiene (canonical design Section 4.2): admission decided when the pose key is formed, before any
        // CSP call (nullptr = always admit). The renderer memoizes the verdict per (content_gen, tile_write_seq).
        using AdmitFn = gp::PoseAdmit (*)(void* ctx, const gp::SurfaceDesc& sd);
        AdmitFn  admit     = nullptr;
        void*    admit_ctx = nullptr;
        // E82 canonical 3D (canonical design Section 3.8).
        bool     canon_enabled = false;
        uint8_t  lod_k         = 0u;    // composite LOD of the build (win.lod.k / last_rendered_win_.lod.k)
        bool     subpixel      = true;  // fractional phase-locked frames displayed at U = t
        bool     snap_allowed  = true;  // gpu_playback_canon3d_snap=1 and invalidate_tiles bound
        uint8_t  phase_div     = 4u;
        uint64_t canon_gen     = 0ULL;  // calibration / latch signature (joins pose_ctx_sig)
        using CanonStateFn = void (*)(void* ctx, uint64_t real_key, bool& out_latched, bool& out_snap_honored);
        CanonStateFn canon_state = nullptr;
        void*        canon_ctx   = nullptr;
    };
    struct PoseBuildStats {
        uint32_t layers = 0u, mode_frame = 0u, mode_xf = 0u, bypass = 0u;
        uint32_t no_room = 0u;         // poses demoted by admission (kPoseRejNoRoom)
        uint32_t canon = 0u;           // canonical layers
        uint32_t canon_rej_mask = 0u;  // bit (1 << CanonReject) of every rejected canonical candidate
        double   canon_tx = 0.0, canon_ty = 0.0;
        int32_t  canon_dx = 0, canon_dy = 0;
        double   canon_rx = 0.0, canon_ry = 0.0;
        int32_t  canon_cox = 0, canon_coy = 0;
    };
    void set_pose_ctx(const PoseCtx& ctx) noexcept { pose_ctx_ = ctx; }
    const PoseCtx& pose_ctx() const noexcept { return pose_ctx_; }
    const PoseBuildStats& pose_build_stats() const noexcept { return pose_stats_; }
    // Test seam: drives build_scene() over fake layers with fake property getters (no CSP process).
    struct TestFns {
        Void1Fn sp_dtor = nullptr; Int1Fn is_passthrough = nullptr; Int2Fn has_flag = nullptr; GetPropIntFn get_int = nullptr;
        GetPropPtrFn get_ptr = nullptr; GetPropSpFn get_sp = nullptr; HasPropFn has_prop = nullptr; GetPropColorFn get_color = nullptr;
    };
    void debug_bind_fns_for_test(const TestFns& f) noexcept {
        fn_sp_dtor_ = f.sp_dtor; fn_is_passthrough_ = f.is_passthrough; fn_has_flag_ = f.has_flag; fn_get_prop_int_ = f.get_int;
        fn_get_prop_ptr_ = f.get_ptr; fn_get_prop_cb20_ = f.get_ptr; fn_get_prop_sp_ = f.get_sp; fn_has_prop_ = f.has_prop;
        fn_get_prop_color_ = f.get_color;
        // Only ready() looks at these three; the scene walk never calls them.
        fn_get_mip_lvl_ = reinterpret_cast<GetMipLevelFn>(f.sp_dtor);
        fn_comp_vr_     = reinterpret_cast<ComputeViewFn>(f.sp_dtor);
        fn_v2c_rc_      = reinterpret_cast<ViewToCliFn>(f.sp_dtor);
    }
    // Test seam: PropBag / GetPropSp bindings used for pose keying.
    void set_pose_prop_fns(const pose3d::PropFns& pf) noexcept { pose_pf_ = pf; }

    // PR 3B: last classify_leaf_fx() rejection reason seen by build_scene (telemetry; UI thread).
    gp::FxProxyReject last_fx_reject() const noexcept { return last_fx_reject_; }
    uint32_t last_leaf_skips() const noexcept { return last_leaf_skips_; }

    // PR 2B: set per paint (UI thread) before build_scene(): reject display-only layers (PropBag 0x2E 2 / 3)
    // that CSP re-composites on its secondary (proof) pass when [PWRender+0x132C] & 0xE (Gate G5 C2).
    void set_proof_disp_check(bool on) noexcept { proof_disp_check_ = on; }

    // Engine 82 lowering policy (gp_lower.hpp). Set from the UI thread via GpuPlaybackRenderer::configure()
    // while no pre-plan is in flight; build_scene() reads it on the same thread.
    void set_policy(const gp::FeaturePolicy& pol) noexcept { policy_ = pol; }
    const gp::FeaturePolicy& policy() const noexcept { return policy_; }
    // PR 1C: EnsureMask's renderer was latched from CompositeLayerStackIntoOffscreen AND matches this
    // view's [CanvasViewRenderer+0x08]; without it RenderCache layers with masks stay Stock.
    void set_mask_materializer_ok(bool ok) noexcept { mask_materializer_ok_ = ok; }
    // E82 canonical 3D (Section 3.6 step 5): re-read the level tables of a lazy color surface after EnsureRendered without a
    // second build_scene. False when [layer+0xB8] no longer holds this cache (the caller then goes Stock).
    bool refresh_lazy_levels(gp::SurfaceDesc& sd) const noexcept {
        if (!sd.is_lazy() || sd.is_mask || sd.layer_ptr == 0u) return false;
        const uint8_t* mip = nullptr;
        if (!read_ptr_at_seh(reinterpret_cast<const uint8_t*>(sd.layer_ptr) + 0xB8, mip) ||
            reinterpret_cast<uint64_t>(mip) != sd.stable_key) {
            return false;
        }
        gp::SurfaceDesc tmp{};
        if (!read_cache_levels(mip, tmp)) return false;
        sd.num_levels = tmp.num_levels;
        for (uint32_t j = 0u; j <= gp::kMaxLod; ++j) sd.levels[j] = tmp.levels[j];
        evict_surface_cache_key(sd.stable_key);
        return true;
    }
    // E82 canonical 3D (I-CANON-SETTLE): level tables of a layer's live [+0xB8] cache, only while the layer is alive and
    // still holds `real_key`.
    bool read_real_cache_levels(uintptr_t layer_ptr, uintptr_t layer_ctrl, uint64_t real_key, gp::SurfaceDesc& out) const noexcept {
        out = gp::SurfaceDesc{};
        if (layer_ptr == 0u || layer_ctrl == 0u || real_key == 0ULL) return false;
        if (!gp::sandbox_detail::seh_layer_alive(layer_ptr, layer_ctrl)) return false;
        const uint8_t* mip = nullptr;
        if (!read_ptr_at_seh(reinterpret_cast<const uint8_t*>(layer_ptr) + 0xB8, mip) || reinterpret_cast<uint64_t>(mip) != real_key) {
            return false;
        }
        return read_cache_levels(mip, out);
    }

    // I-MAT-INVAL: drop every cached SurfaceDesc of a surface CSP may have rewritten.
    void evict_surface_cache_key(uint64_t stable_key) const noexcept {
        for (auto it = surface_cache_.begin(); it != surface_cache_.end();) {
            if (it->second.stable_key == stable_key || static_cast<uint64_t>(it->first.ptr) == stable_key) it = surface_cache_.erase(it);
            else ++it;
        }
    }

    bool ready() const noexcept {
        return fn_sp_dtor_ && fn_is_passthrough_ && fn_has_flag_ &&
               fn_get_prop_int_ && fn_get_prop_ptr_ && fn_get_prop_cb20_ &&
               fn_get_prop_sp_ && fn_has_prop_ && fn_get_prop_color_ &&
               fn_get_mip_lvl_ && fn_comp_vr_ && fn_v2c_rc_;
    }

    struct ViewSnapshot {
        void*    canvas_model = nullptr;
        void*    model_ctrl   = nullptr;
        void*    root_layer   = nullptr;
        void*    layer_ren    = nullptr;
        int32_t  canvas_w     = 0;
        int32_t  canvas_h     = 0;
        int32_t  cur_mip      = 0;
        int32_t  hide_draft   = 0;
        bool     is_main_view = false;
        bool     blank_white  = false;   // +0x1330 blank-white view (BlankWhiteView)
        // PR 2B (Gate G5 C1 / C2): PWRender Color Profile Proofing facts.
        struct ProofFacts {
            bool      requested = false; // [r+0x138] != 0
            bool      active    = false; // [r+0x138] && [r+0x68] && ([r+0x132C] & 1) && [r+0x38]
            bool      settled   = false; // [r+0x78] == 0 && [r+0x7C] == 0 (settings pushed into the converter)
            bool      subset    = false; // [r+0x1338] != 0 (restricted layer subset view)
            uint32_t  mask132c  = 0u;
            uintptr_t conv      = 0u;    // PWColorTranslation* [r+0x68]
            uintptr_t conv_ctrl = 0u;    // its control block [r+0x70]
            uint64_t  key       = 0ULL;  // content hash of every proof field (0 = unavailable)
        } proof{};
        double   dpi_scale    = 1.0;     // dst_dc GetDpiScale() (HiDpiView)
        uint32_t view_inelig  = 0u;      // IneligibleBit when the view itself forces Stock
        bool     settle_geom_valid = false; // Issue #111: eff_cli_rc & vp.window_off valid before view-level reject
        int32_t  eff_cli_rc[4]{ 0, 0, 0, 0 }; // Issue #111: effective painted client rect = intersect(wrc, dirty, dc_clip) + dc_org
        GpuViewportFrameParams vp{};
    };

    void release_snapshot(ViewSnapshot& snap) const noexcept {
        if (snap.model_ctrl && fn_sp_dtor_) {
            BoostSharedPtr tmp{ static_cast<uint8_t*>(snap.canvas_model), static_cast<uint8_t*>(snap.model_ctrl) };
            fn_sp_dtor_(&tmp);
        }
        snap.canvas_model = nullptr;
        snap.model_ctrl   = nullptr;
    }

    // PR 2B (Gate G5 §0 C1 / §3): PWRender proof predicate + content key. Plain reads plus PWString::GetData
    // (0x1421823D0) for the three profile strings; runs inside the caller's SEH frame (UI thread).
    // Key = H(conv, +0x130, +0x134, str +0x140 / +0x170 / +0x13F8, +0x1A0, bytes +0x1A4..+0x1324, +0x138,
    //         +0x132C & 1, [conv+0xB0]). 0 when the string accessor is unavailable (proof -> Stock).
    void read_proof_facts(const uint8_t* r, CspSceneReader::ViewSnapshot::ProofFacts& pf) const {
        pf = {};
        const int32_t f138 = *reinterpret_cast<const int32_t*>(r + 0x138);
        pf.requested = (f138 != 0);
        pf.mask132c  = *reinterpret_cast<const uint32_t*>(r + 0x132C);
        pf.subset    = (*reinterpret_cast<const void* const*>(r + 0x1338) != nullptr);
        pf.conv      = *reinterpret_cast<const uintptr_t*>(r + 0x68);
        pf.conv_ctrl = *reinterpret_cast<const uintptr_t*>(r + 0x70);
        pf.active    = gp::proof_predicate(f138, pf.conv, pf.mask132c, *reinterpret_cast<const uintptr_t*>(r + 0x38));
        pf.settled   = (*reinterpret_cast<const uint8_t*>(r + 0x78) == 0u) && (*reinterpret_cast<const uint8_t*>(r + 0x7C) == 0u);
        if (!pf.active || !fn_pwstr_data_) return;
        uint64_t h = 0xCBF29CE484222325ULL;
        auto mix_b = [&](uint8_t b) noexcept { h ^= b; h *= 0x100000001B3ULL; };
        auto mix_u64 = [&](uint64_t v) noexcept { for (int i = 0; i < 8; ++i) mix_b(static_cast<uint8_t>(v >> (8 * i))); };
        auto mix_str = [&](uint32_t off) {
            const wchar_t* d = fn_pwstr_data_(r + off);
            uint32_t len = 0u;
            if (d) { for (; len < 1024u && d[len] != 0; ++len) { mix_b(static_cast<uint8_t>(d[len])); mix_b(static_cast<uint8_t>(d[len] >> 8)); } }
            mix_u64(0x5354520000000000ULL | len); // "STR" + length terminator
        };
        mix_u64(pf.conv);
        mix_u64(*reinterpret_cast<const uint32_t*>(r + 0x130));
        mix_u64(*reinterpret_cast<const uint32_t*>(r + 0x134));
        mix_str(0x140);
        mix_str(0x170);
        mix_str(0x13F8);
        mix_u64(*reinterpret_cast<const uint32_t*>(r + 0x1A0));
        for (uint32_t o = 0x1A4u; o < 0x1324u; ++o) mix_b(r[o]);
        mix_u64(static_cast<uint64_t>(static_cast<uint32_t>(f138)));
        mix_u64(pf.mask132c & 1u);
        mix_u64(*reinterpret_cast<const uintptr_t*>(pf.conv + 0xB0));
        pf.key = h | 1ULL;
    }

    bool capture_view_snapshot_seh(
        void*          self,
        void*          canvas_dc,
        const int32_t* dirty_cli_rect,
        void*          win_off,
        ViewSnapshot&  out,
        uint32_t&      out_fail_step
    ) const noexcept {
        out = ViewSnapshot{};
        out_fail_step = 0u;
        if (!ready() || !self || !canvas_dc || !dirty_cli_rect) { out_fail_step = 101u; return false; }
        using GetDcOriginFn = void*(__fastcall*)(void*, int32_t*);
        using GetDcClipFn   = void*(__fastcall*)(void*, int32_t*);
        using GetDpiScaleFn = double(__fastcall*)(void*);

        __try {
            const auto* r  = reinterpret_cast<const uint8_t*>(self);
            const auto* dc = reinterpret_cast<const uint8_t*>(canvas_dc);
            void* dst_dc   = *reinterpret_cast<void* const*>(dc);
            if (!dst_dc) { out_fail_step = 102u; return false; }

            // Lock weak_ptr<PWCanvasModel> at [self + 0x18 / +0x20]
            void* m_ptr  = nullptr;
            void* m_ctrl = *reinterpret_cast<void* const*>(r + 0x20);
            if (m_ctrl) {
                auto* uses = reinterpret_cast<volatile long*>(reinterpret_cast<uint8_t*>(m_ctrl) + 0x08);
                long c = *uses;
                while (c > 0) {
                    const long prev = _InterlockedCompareExchange(uses, c + 1, c);
                    if (prev == c) { m_ptr = *reinterpret_cast<void* const*>(r + 0x18); break; }
                    c = prev;
                }
                if (!m_ptr) m_ctrl = nullptr;
            }
            if (!m_ptr) { out_fail_step = 103u; return false; }
            out.canvas_model = m_ptr;
            out.model_ctrl   = m_ctrl;
            out.root_layer   = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(m_ptr) + 0x08);
            out.layer_ren    = *reinterpret_cast<void* const*>(r + 0x08);

            const int32_t* wrc = reinterpret_cast<const int32_t*>(dc + 8);
            const int32_t widget_w = wrc[2] - wrc[0];
            const int32_t widget_h = wrc[3] - wrc[1];
            void* dc_tgt_off = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(dst_dc) + 0x128);
            if (widget_w >= 400 && widget_h >= 300 && dc_tgt_off != nullptr && win_off == nullptr) {
                out.is_main_view = false;
                out_fail_step = 104u;
                return false;
            }
            out.is_main_view = is_e82_main_view(widget_w, widget_h, dc_tgt_off, win_off);
            if (!out.is_main_view) return true;

            void** vtbl = *reinterpret_cast<void***>(dst_dc);
            int32_t dc_org[2]{ 0, 0 };
            int32_t dc_clip[4]{ 0, 0, 0, 0 };
            reinterpret_cast<GetDcOriginFn>(vtbl[0x10 / 8])(dst_dc, dc_org);
            reinterpret_cast<GetDcClipFn>(vtbl[0x20 / 8])(dst_dc, dc_clip);
            {
                const int32_t ix0 = std::max(wrc[0], std::max(dirty_cli_rect[0], dc_clip[0]));
                const int32_t iy0 = std::max(wrc[1], std::max(dirty_cli_rect[1], dc_clip[1]));
                const int32_t ix1 = std::min(wrc[2], std::min(dirty_cli_rect[2], dc_clip[2]));
                const int32_t iy1 = std::min(wrc[3], std::min(dirty_cli_rect[3], dc_clip[3]));
                out.eff_cli_rc[0] = ix0 + dc_org[0];
                out.eff_cli_rc[1] = iy0 + dc_org[1];
                out.eff_cli_rc[2] = ix1 + dc_org[0];
                out.eff_cli_rc[3] = iy1 + dc_org[1];
            }
            out.vp.window_off     = dc_tgt_off;
            out.settle_geom_valid = true;

            // PR 2B (Gate G5 C1): the effective proof predicate on PWRender (not +0x132C alone).
            read_proof_facts(r, out.proof);
            // Gate G5 C2: a restricted layer-subset view renders through 0x1425B2A30, not the document composite.
            if (out.proof.subset) { out.view_inelig = gp::kIneligColorProof; out_fail_step = 120u; return false; }
            // Blank-white view (+0x1330) is lifted by BlankWhiteView; an active proof lowers to ColorProofView
            // (vp_ps_ proof LUT) unless killed; blank-white + proof stays Stock.
            const bool blank_white = (*reinterpret_cast<const int32_t*>(r + 0x1330) != 0);
            if (blank_white || out.proof.active) {
                const gp::LayerPlan vb = gp::plan_view(1.0, blank_white, out.proof.active, policy_);
                if (vb.rejected()) { out.view_inelig = vb.inelig; out_fail_step = 105u; return false; }
            }
            out.blank_white = blank_white;
            // NOTE: Do NOT reject [r+0x13D0] && [r+0x13CC] here! Disassembly of 0x14250D930 /
            // 0x14250D860 / 0x142508D53..DEA proves that pair is CSP's normal playback precache
            // load/save gate (always set during live playback), NOT a visual post-pass overlay.
            out.hide_draft = *reinterpret_cast<const int32_t*>(r + 0x1324);

            if (out.layer_ren) {
                const auto* lr = reinterpret_cast<const uint8_t*>(out.layer_ren);
                if (*reinterpret_cast<const uint32_t*>(lr + 0xB8) != 0u ||
                    *reinterpret_cast<const uint32_t*>(lr + 0xBC) != 0u) { out_fail_step = 107u; return false; }
                if (*reinterpret_cast<const void* const*>(lr + 0xD0) != *reinterpret_cast<const void* const*>(lr + 0xD8) &&
                    *reinterpret_cast<const void* const*>(lr + 0xC0) != nullptr) { out_fail_step = 108u; return false; }
                if (*reinterpret_cast<const void* const*>(lr + 0x60) != *reinterpret_cast<const void* const*>(lr + 0x68) ||
                    *reinterpret_cast<const void* const*>(lr + 0x78) != *reinterpret_cast<const void* const*>(lr + 0x80) ||
                    *reinterpret_cast<const void* const*>(lr + 0x98) != *reinterpret_cast<const void* const*>(lr + 0xA0)) { out_fail_step = 109u; return false; }
            }

            const int32_t use_alt_mip = *reinterpret_cast<const int32_t*>(r + 0x132C);
            void* mip_chain = *reinterpret_cast<void* const*>(r + (use_alt_mip ? 0x38 : 0x28));
            if (!mip_chain) mip_chain = *reinterpret_cast<void* const*>(r + 0x28);
            if (!mip_chain) { out_fail_step = 110u; return false; }
            const int32_t cur_mip = *reinterpret_cast<const int32_t*>(r + 0x90);
            if (cur_mip < 0 || cur_mip > static_cast<int32_t>(gp::kMaxLod)) { out_fail_step = 111u; return false; }
            out.cur_mip = cur_mip;

            BoostSharedPtr sp_l0{ nullptr, nullptr };
            fn_get_mip_lvl_(mip_chain, &sp_l0, 0);
            if (!sp_l0.ptr) { out_fail_step = 112u; return false; }
            out.canvas_w = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_l0.ptr) + 0x60);
            out.canvas_h = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_l0.ptr) + 0x64);
            const int32_t bpc = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_l0.ptr) + 0x9C);
            if (sp_l0.ptr || sp_l0.ctrl) fn_sp_dtor_(&sp_l0);
            if (bpc != 1 || out.canvas_w <= 0 || out.canvas_h <= 0 ||
                out.canvas_w > gp::kMaxCanvasDim || out.canvas_h > gp::kMaxCanvasDim) {
                out_fail_step = 113u;
                return false;
            }
            // LargeCanvas (> 8192) runs through the fixed-capacity FrameWindow unless its bit is killed.
            if (const gp::LayerPlan cp = gp::plan_canvas(out.canvas_w, out.canvas_h, policy_); cp.rejected()) {
                out.view_inelig = cp.inelig;
                out_fail_step = 113u;
                return false;
            }

            const double dpi = reinterpret_cast<GetDpiScaleFn>(vtbl[0x28 / 8])(dst_dc);
            if (const gp::LayerPlan vp_plan = gp::plan_view(dpi, false, false, policy_); vp_plan.rejected()) {
                out.view_inelig = vp_plan.inelig;
                out_fail_step = 114u;
                return false;
            }
            const bool hidpi = std::fabs(dpi - 1.0) > 1e-4;
            out.dpi_scale = hidpi ? dpi : 1.0;
            if (is_e82_canvas_occluded_by_ui(wrc, dirty_cli_rect, dc_clip)) {
                out_fail_step = 117u;
                return false;
            }

            // Use the full canvas widget rect wrc (already verified >= 400x300 and unoccluded by dc_clip),
            // so partial dirty-rect invalidations (tooltips, timeline clicks) never shrink the
            // DComp viewport scope, while overlapping CSP UI panels/popups always fall back cleanly!
            out.vp = GpuViewportFrameParams{};
            out.vp.clip_x0    = wrc[0] + dc_org[0];
            out.vp.clip_y0    = wrc[1] + dc_org[1];
            out.vp.clip_x1    = wrc[2] + dc_org[0];
            out.vp.clip_y1    = wrc[3] + dc_org[1];
            if (out.vp.clip_x0 < 0 || out.vp.clip_y0 < 0 ||
                out.vp.clip_x1 <= out.vp.clip_x0 || out.vp.clip_y1 <= out.vp.clip_y0) {
                out_fail_step = 118u;
                return false;
            }
            out.vp.window_off = dc_tgt_off;

            int32_t view_rc[4]{};
            fn_comp_vr_(self, view_rc, canvas_dc, wrc);
            if (view_rc[0] >= view_rc[2] || view_rc[1] >= view_rc[3]) {
                out.vp.all_surround = true;
            } else {
                int32_t dst_cli_rc[4]{};
                fn_v2c_rc_(self, dst_cli_rc, canvas_dc, view_rc);
                if (!hidpi) {
                    if ((dst_cli_rc[2] - dst_cli_rc[0]) != (view_rc[2] - view_rc[0]) ||
                        (dst_cli_rc[3] - dst_cli_rc[1]) != (view_rc[3] - view_rc[1])) {
                        out_fail_step = 116u;
                        return false;
                    }
                    out.vp.origin_x = (dst_cli_rc[0] - view_rc[0]) + dc_org[0];
                    out.vp.origin_y = (dst_cli_rc[1] - view_rc[1]) + dc_org[1];
                } else {
                    // HiDPI (view px = client px * dpi), same convention as Smart Fill's verified
                    // CanvasViewportTransform: origin = client corner, bias = view corner.
                    const double cli_w = static_cast<double>(dst_cli_rc[2] - dst_cli_rc[0]);
                    const double cli_h = static_cast<double>(dst_cli_rc[3] - dst_cli_rc[1]);
                    const double vw    = static_cast<double>(view_rc[2] - view_rc[0]);
                    const double vh    = static_cast<double>(view_rc[3] - view_rc[1]);
                    if (cli_w <= 0.0 || cli_h <= 0.0 || std::fabs(cli_w * dpi - vw) > 4.0 || std::fabs(cli_h * dpi - vh) > 4.0) {
                        out_fail_step = 116u;
                        return false;
                    }
                    out.vp.origin_x    = dst_cli_rc[0] + dc_org[0];
                    out.vp.origin_y    = dst_cli_rc[1] + dc_org[1];
                    out.vp.view_bias_x = static_cast<double>(view_rc[0]);
                    out.vp.view_bias_y = static_cast<double>(view_rc[1]);
                }
            }
            out.vp.dpi_scale   = out.dpi_scale;
            out.vp.blank_white = blank_white;
            std::memcpy(out.vp.matrix6, r + 0xC8, sizeof(out.vp.matrix6));
            out.vp.zoom_scale       = *reinterpret_cast<const double*>(r + 0x100);
            out.vp.checker_sz       = *reinterpret_cast<const int32_t*>(r + 0x108);
            out.vp.half_px_center   = *reinterpret_cast<const int32_t*>(r + 0x1374);
            out.vp.checker_a_rgb[0] = r[0x10C + 3]; out.vp.checker_a_rgb[1] = r[0x10C + 7]; out.vp.checker_a_rgb[2] = r[0x10C + 11];
            out.vp.checker_b_rgb[0] = r[0x118 + 3]; out.vp.checker_b_rgb[1] = r[0x118 + 7]; out.vp.checker_b_rgb[2] = r[0x118 + 11];
            out.vp.surround_rgb[0]  = r[0x124 + 3]; out.vp.surround_rgb[1]  = r[0x124 + 7]; out.vp.surround_rgb[2]  = r[0x124 + 11];
            out.vp.active = true;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_fail_step = 119u;
            return false;
        }
    }

    bool lock_root_from_renderer_seh(
        void*    renderer,
        void*&   out_model,
        void*&   out_model_ctrl,
        void*&   out_root_layer,
        void*&   out_layer_ren,
        int32_t& out_w,
        int32_t& out_h
    ) const noexcept {
        out_model = out_model_ctrl = out_root_layer = out_layer_ren = nullptr;
        out_w = out_h = 0;
        if (!ready() || !renderer) return false;
        __try {
            const auto* r = reinterpret_cast<const uint8_t*>(renderer);
            const bool proof_on = gp::proof_predicate(*reinterpret_cast<const int32_t*>(r + 0x138),
                                                      *reinterpret_cast<const uintptr_t*>(r + 0x68),
                                                      *reinterpret_cast<const uint32_t*>(r + 0x132C),
                                                      *reinterpret_cast<const uintptr_t*>(r + 0x38));
            if (*reinterpret_cast<const void* const*>(r + 0x1338) != nullptr) return false; // Gate G5 C2
            if ((*reinterpret_cast<const int32_t*>(r + 0x1330) != 0 || proof_on) &&
                gp::plan_view(1.0, *reinterpret_cast<const int32_t*>(r + 0x1330) != 0, proof_on, policy_).rejected()) {
                return false;
            }
            void* m_ptr  = nullptr;
            void* m_ctrl = *reinterpret_cast<void* const*>(r + 0x20);
            if (m_ctrl) {
                auto* uses = reinterpret_cast<volatile long*>(reinterpret_cast<uint8_t*>(m_ctrl) + 0x08);
                long c = *uses;
                while (c > 0) {
                    const long prev = _InterlockedCompareExchange(uses, c + 1, c);
                    if (prev == c) { m_ptr = *reinterpret_cast<void* const*>(r + 0x18); break; }
                    c = prev;
                }
                if (!m_ptr) m_ctrl = nullptr;
            }
            if (!m_ptr) return false;
            out_model      = m_ptr;
            out_model_ctrl = m_ctrl;
            out_root_layer = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(m_ptr) + 0x08);
            out_layer_ren  = *reinterpret_cast<void* const*>(r + 0x08);
            const int32_t use_alt_mip = *reinterpret_cast<const int32_t*>(r + 0x132C);
            void* mip_chain = *reinterpret_cast<void* const*>(r + (use_alt_mip ? 0x38 : 0x28));
            if (!mip_chain) mip_chain = *reinterpret_cast<void* const*>(r + 0x28);
            if (mip_chain) {
                BoostSharedPtr sp_l0{ nullptr, nullptr };
                fn_get_mip_lvl_(mip_chain, &sp_l0, 0);
                if (sp_l0.ptr) {
                    out_w = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_l0.ptr) + 0x60);
                    out_h = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_l0.ptr) + 0x64);
                }
                if (sp_l0.ptr || sp_l0.ctrl) fn_sp_dtor_(&sp_l0);
            }
            return (out_root_layer != nullptr && out_w > 0 && out_h > 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void clear_surface_cache() const noexcept {
        surface_cache_.clear();
        surface_cache_seq_         = 0ULL;
        surface_cache_content_gen_ = 0ULL;
    }

    bool build_scene(
        void*             canvas_model,
        void*             root_layer,
        void*             layer_ren,
        int32_t           canvas_w,
        int32_t           canvas_h,
        int32_t           hide_draft,
        bool              census_all_cels,
        gp::FrameScene&   out_scene,
        gp::SurfaceTable& out_surfaces,
        uint32_t&         out_layers_total,
        uint32_t&         out_layers_visible,
        uint64_t          tile_write_seq = 0ULL,
        uint64_t*         out_surf_cache_hits = nullptr,
        uint64_t          content_gen = 0ULL
    ) const noexcept {
        out_scene.clear();
        out_surfaces.clear();
        out_scene.canvas_w = canvas_w;
        out_scene.canvas_h = canvas_h;
        out_scene.doc_id   = reinterpret_cast<uint64_t>(canvas_model);
        out_scene.census   = census_all_cels; // I-CENSUS-PURE: never materialized
        out_layers_total   = 0u;
        out_layers_visible = 0u;
        last_leaf_skips_   = 0u;
        if (out_surf_cache_hits) *out_surf_cache_hits = 0ULL;

        if (!ready() || !root_layer || canvas_w <= 0 || canvas_h <= 0) {
            out_scene.ineligible.feature_mask |= gp::kIneligNoRoot;
            out_scene.ineligible.reject_branch = 9u;
            return false;
        }
        if (const gp::LayerPlan cp = gp::plan_canvas(canvas_w, canvas_h, policy_); cp.rejected()) {
            out_scene.ineligible.feature_mask |= cp.inelig;
            out_scene.ineligible.reject_branch = 9u;
            out_scene.ineligible.reject_feature = static_cast<uint8_t>(cp.feature);
            return false;
        }

        if (should_e82_clear_surface_cache(tile_write_seq, surface_cache_seq_,
                                           content_gen, surface_cache_content_gen_,
                                           surface_cache_.size())) {
            surface_cache_.clear();
            surface_cache_seq_         = tile_write_seq;
            surface_cache_content_gen_ = content_gen;
        }

        int32_t excl_keys[16]{ 2, 3 };
        int     excl_count = 2;
        if (layer_ren && !read_excl_keys_seh(layer_ren, excl_keys, 16, excl_count)) {
            out_scene.ineligible.feature_mask |= gp::kIneligSehFault; // half a list would draw a layer CSP leaves out
            return false;
        }

        int node_budget = 8192;
        WalkState ws{
            &out_scene, &out_surfaces, excl_keys, excl_count, hide_draft,
            census_all_cels, &node_budget, &out_layers_total, &out_layers_visible,
            tile_write_seq != 0ULL, out_surf_cache_hits
        };
        ws.proof_disp_check = proof_disp_check_;
        ws.renderer_flags   = read_renderer_flags_seh(layer_ren); // PR 3B
        pose_stats_         = PoseBuildStats{};                   // E82 pose cache (per build)
        last_fx_reject_     = gp::FxProxyReject::None;
        const bool ok = [&]() noexcept -> bool {
            try {
                return walk_root(root_layer, ws);
            } catch (...) {
                return false;
            }
        }();
        if (!ok && !out_scene.ineligible.any()) {
            out_scene.ineligible.feature_mask |= gp::kIneligSehFault;
        }
        // P1-15: deepest native CSP mip level over the color surfaces (composite LOD cap = this + 1).
        uint8_t max_mip = 0u;
        bool any_color = false;
        for (size_t i = 1u; i < out_surfaces.descs.size(); ++i) {
            const gp::SurfaceDesc& d = out_surfaces.descs[i];
            if (d.is_mask || d.num_levels == 0u) continue;
            any_color = true;
            max_mip = std::max<uint8_t>(max_mip, static_cast<uint8_t>(d.num_levels - 1u));
        }
        out_scene.max_csp_mip = any_color ? max_mip : gp::kMaxLod;
        // PR 1D (I-COLORIZE-ALPHA): a colorized clip-group base is tinted raw (opacity 256) and the group Blend
        // applies its opacity; CSP folds opacity into the eval. Only identical when the base opacity is 256.
        if (gp::colorized_clip_base_needs_stock(out_scene)) {
            out_scene.ineligible.feature_mask |= gp::kIneligLayerFx5DE;
        }
        out_scene.colorize_hash = gp::scene_colorize_hash(out_scene);
        // PR 3A (Gate G5 C8): fill settings identity rides the same reuse / pre-plan key (I-KEY-COMPLETE).
        out_scene.fill_hash = gp::scene_fill_hash(out_scene);
        if (out_scene.fill_hash != 0ULL) {
            out_scene.colorize_hash ^= (out_scene.fill_hash * 0xBF58476D1CE4E5B9ULL) | 1ULL;
        }
        // PR 3B (I-KEY-COMPLETE): every effect parameter / Layer Color edit changes fx_hash -> reuse miss + pre-plan
        // invalidation. A ProxyFx clip-group base is not verified -> Stock.
        if (gp::proxy_fx_clip_base_needs_stock(out_scene, out_surfaces)) {
            out_scene.ineligible.feature_mask  |= gp::kIneligUnmatSpecial;
            out_scene.ineligible.reject_feature = static_cast<uint8_t>(gp::FeatureId::LeafLayerFx);
        }
        out_scene.fx_hash = gp::scene_fx_hash(out_scene);
        if (out_scene.fx_hash != 0ULL) {
            out_scene.colorize_hash ^= (out_scene.fx_hash * 0x94D049BB133111EBULL) | 1ULL;
        }
        return !out_scene.ineligible.any();
    }

private:
    struct SurfaceCacheKey {
        uintptr_t ptr        = 0u;
        uint8_t   is_mipmap  = 0u;
        uint8_t   is_mask    = 0u;
        bool operator==(const SurfaceCacheKey& o) const noexcept {
            return ptr == o.ptr && is_mipmap == o.is_mipmap && is_mask == o.is_mask;
        }
    };
    struct SurfaceCacheKeyHash {
        size_t operator()(const SurfaceCacheKey& k) const noexcept {
            uint64_t h = static_cast<uint64_t>(k.ptr) ^ (static_cast<uint64_t>(k.is_mipmap) << 61) ^ (static_cast<uint64_t>(k.is_mask) << 62);
            h ^= (h >> 33); h *= 0xFF51AFD7ED558CCDULL; h ^= (h >> 33);
            return static_cast<size_t>(h);
        }
    };

    struct WalkState {
        gp::FrameScene*   scene;
        gp::SurfaceTable* surfaces;
        const int32_t*    excl_keys;
        int               excl_count;
        int32_t           hide_draft;
        bool              census_all_cels;
        int*              budget;
        uint32_t*         layers_total;
        uint32_t*         layers_visible;
        bool              allow_surf_cache;
        uint64_t*         surf_cache_hits;
        bool              proof_disp_check = false; // PR 2B (Gate G5 C2)
        uint32_t          renderer_flags   = 0u;    // PR 3B: [PWLayerRenderer+0xB8] | [+0xBC] << 1 (ProxyFx key)
    };


    struct LayerPod {
        uint32_t vis         = 0u;
        uint32_t flags       = 0u;
        uint32_t clip_flg    = 0u;
        uint32_t opacity     = 0u;
        uint32_t blend_mode  = 0u;
        uint32_t is_fld      = 0u;
        int32_t  layer_ox    = 0;
        int32_t  layer_oy    = 0;
        int32_t  mask_ox     = 0;
        int32_t  mask_oy     = 0;
        const BoostSharedPtr* ch_beg = nullptr;
        const BoostSharedPtr* ch_end = nullptr;
        const uint8_t* mipmap   = nullptr;
        const void*    off88    = nullptr;
        const uint8_t* mask_98  = nullptr;
        const uint8_t* mask_c8  = nullptr;
        int32_t  prop_0c     = 0;
        int32_t  prop_2e     = 0;
        int32_t  prop_5de    = 0;
        int32_t  prop_640    = 0;
        int32_t  prop_7d0    = 0; // Issue #113: Animation Folder flag (0x1424F3D50)
        int32_t  prop_7da    = 0;
        int32_t  prop_83f    = 0; // Issue #113: CSP active keyframe rendering flag (own OR inherited ancestor)
        int32_t  prop_840    = 0;
        bool     is_disabled_2d_camera = false; // 0x1424F71D0: HasProp(0x0A8C) && PropInt(0x0AA0) == 0
        bool     has_0848    = false;           // untransformed raster source swapped from PropID 0x0848 / 0x006E
        bool     is_passthrough = false;
        bool     has_flag10     = false;
        void*    cb20           = nullptr;
        int32_t  cb20_kind      = 0;       // PR 2A: PropID 0x21 (0x0D = tonal correction, Gate G4)
        void*    cb50           = nullptr;
        bool     is_3d          = false;
        bool     is_vector      = false;
        bool     is_text        = false;
        bool     is_fx_prop     = false;
        bool     has_prop_708   = false;
        bool     has_prop_709   = false;
        uint8_t  paper_r = 255u, paper_g = 255u, paper_b = 255u;
        bool     has_kf_xf      = false;
        bool     kf_is_affine   = false;
        bool     kf_is_homography = false; // PR 4: mode 2 xf decoded into kf_h (forward, layer-local -> layer space)
        bool     kf_h_nearest     = false; // PR 4: CSP samples this projective xf with nearest (else Keys bicubic)
        double   kf_h[9]{};
        bool     kf_from_0834   = false;
        bool     kf_from_0064   = false;
        bool     kf_from_0a8c   = false;
        bool     has_0852       = false;
        int32_t  ox_852         = 0;
        int32_t  oy_852         = 0;
        bool     has_0854       = false;
        int32_t  ox_854         = 0;
        int32_t  oy_854         = 0;
        bool     has_cam_0a96   = false;
        double   cam_0a96_x     = 0.0;
        double   cam_0a96_y     = 0.0;
        double   kf_core[8]{};
        double   kf_angle       = 0.0;
        double   kf_submat[6]{};
        // PR 1C: CSP's own (transformed) caches + raw offsets, before the 0x0848 untransformed override.
        const uint8_t* cache_mipmap = nullptr; // [layer+0xB8]
        int32_t  cache_ox = 0, cache_oy = 0;   // [+0x180]+[+0x188], [+0x184]+[+0x18C]
        int32_t  off[8]{};                     // [+0x180, +0x184, +0x188, +0x18C, +0x190, +0x194, +0x198, +0x19C]
        // PR 1D Gate G3 property table (raw inputs of gp::resolve_colorize).
        gp::ColorizeInputs cz{};
        // Issue #109: exact rbpp from [layer+0x88]->+0xA0 or mipmap Level-0 ->+0xA0 (default 4, never falsely 0).
        uint32_t inferred_rbpp = 4u;
        // PR 3A (Gate G5 C7 / C8): lazy-raster fill identity (PropID 0x1F render type + 0x320 / 0x64 holder).
        gp::FillKind fill_kind     = gp::FillKind::None;
        int32_t      fill_type     = 0;
        uint32_t     flags160      = 0u;
        uintptr_t    fill_holder   = 0u; // boost::any holder of PropID 0x320 / 0x64 (swapped on every set)
        uintptr_t    fill_payload0 = 0u; // first qword of that holder's payload (shared_ptr target / blob head)
        // PR 3B (Gate G5B): PropID 0x12C PWLayerEffectInfo (held alive by the layer) + the layer's own color chain ctrl.
        const uint8_t* fx_info    = nullptr;
        uintptr_t      chain_ctrl = 0u;      // [layer+0xC0] (shared_ptr ctrl of [layer+0xB8], 0x1412B3B00)
    };

    // PR 3B (Gate G5B): classify an active PropID 0x12C effect leaf and compute its fx_key (canonical parameter hash
    // x Layer Color props x renderer flags). Pure reads only (SEH), zero CSP calls.
    gp::FxProxyVerdict classify_proxy_fx(const LayerPod& lp, bool is_lazy, bool masked, bool clipped, bool animated,
                                         uint32_t renderer_flags, gp::FxInfoParams& prm, uint64_t& fx_key) const noexcept {
        fx_key = 0ULL;
        gp::FxProxyInputs in{};
        in.has_fx_info = lp.is_fx_prop && lp.fx_info != nullptr;
        in.cb50_is_fx  = (lp.cb50 != nullptr) && layer_fx_cb50_ && lp.cb50 == layer_fx_cb50_;
        in.is_folder   = false;
        in.is_paper    = false;
        in.is_special  = is_lazy || lp.is_3d || lp.is_vector || lp.is_text || lp.has_flag10 ||
                         lp.fill_kind != gp::FillKind::None;
        in.animated    = animated;
        in.has_mask    = masked;
        in.clipped     = clipped;
        in.opacity     = static_cast<uint16_t>(std::min<uint32_t>(lp.opacity, 256u));
        in.blend       = static_cast<uint8_t>(std::min<uint32_t>(lp.blend_mode, 255u));
        in.tone_5de    = (lp.prop_5de != 0);
        in.prop_640    = (lp.prop_640 != 0);
        uint64_t ph = 0ULL;
        if (in.has_fx_info) ph = gp::hash_layer_effect_info_seh(lp.fx_info, &prm, fx_info_vtbl_);
        in.info_readable = (ph != 0ULL);
        const gp::FxProxyVerdict v = gp::classify_leaf_fx(in);
        if (v == gp::FxProxyVerdict::Stock) last_fx_reject_ = in.reject;
        if (v != gp::FxProxyVerdict::Proxy) return v;
        gp::FxColorProps cp{};
        cp.p0c  = lp.prop_0c;
        cp.p5de = lp.prop_5de;
        cp.p640 = lp.prop_640;
        for (int k = 0; k < 3; ++k) { cp.c0a[k] = lp.cz.c0a[k]; cp.c0b[k] = lp.cz.c0b[k]; }
        for (int k = 0; k < 8; ++k) cp.t5dc[k] = lp.cz.tone[k];
        cp.renderer_flags = renderer_flags;
        fx_key = gp::proxy_fx_key(ph, gp::fx_color_props_key(cp));
        return v;
    }

    static uint32_t read_renderer_flags_seh(const void* layer_ren) noexcept {
        if (!layer_ren) return 0u;
        __try {
            const auto* r = reinterpret_cast<const uint8_t*>(layer_ren);
            return (*reinterpret_cast<const int32_t*>(r + 0xB8) != 0 ? 1u : 0u) |
                   (*reinterpret_cast<const int32_t*>(r + 0xBC) != 0 ? 2u : 0u);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0u;
        }
    }

    // false: the list exists but could not be read completely.
    static bool read_excl_keys_seh(void* layer_ren, int32_t* keys, int max_keys, int& out_cnt) noexcept {
        __try {
            const auto* ren = reinterpret_cast<const uint8_t*>(layer_ren);
            const uint64_t cnt = *reinterpret_cast<const uint64_t*>(ren + 0x108);
            if (cnt == 0) return true;
            if (cnt > static_cast<uint64_t>(max_keys)) return false;
            const auto* head = *reinterpret_cast<const uint8_t* const*>(ren + 0x100);
            if (!head) return false;
            out_cnt = 0;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            uint64_t seen = 0;
            int steps = 256; // at most 16 keys: a longer walk is a list being changed under us
            while (cur && cur != head && seen < cnt) {
                keys[out_cnt++] = *reinterpret_cast<const int32_t*>(cur + 0x1C);
                ++seen;
                const auto* right = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
                if (right && right[0x19] == 0) {
                    cur = right;
                    const auto* left = *reinterpret_cast<const uint8_t* const*>(cur);
                    while (left && left[0x19] == 0) { if (--steps < 0) return false; cur = left; left = *reinterpret_cast<const uint8_t* const*>(cur); }
                } else {
                    const auto* par = *reinterpret_cast<const uint8_t* const*>(cur + 0x08);
                    while (par && par[0x19] == 0 && cur == *reinterpret_cast<const uint8_t* const*>(par + 0x10)) {
                        if (--steps < 0) return false;
                        cur = par; par = *reinterpret_cast<const uint8_t* const*>(par + 0x08);
                    }
                    cur = par;
                }
            }
            return seen == cnt;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool find_prop_payload_seh(const uint8_t* layer, int32_t prop_id, const uint8_t*& out_payload) noexcept {
        out_payload = nullptr;
        if (!layer) return false;
        __try {
            // Verified byte-for-byte from PWLayer::GetProp<T> @ 0x1423BF630 / 0x1423BF410:
            // [layer + 0x68] = std::map<int32_t, boost::any> sentinel head node
            const auto* head = *reinterpret_cast<const uint8_t* const*>(layer + 0x68);
            if (!head) return false;
            const auto* node = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
            const auto* cand = head;
            for (int guard = 0; guard < 128 && node && *(node + 0x19) == 0u; ++guard) {
                const int32_t k = *reinterpret_cast<const int32_t*>(node + 0x20);
                if (k < prop_id) {
                    node = *reinterpret_cast<const uint8_t* const*>(node + 0x10);
                } else {
                    cand = node;
                    node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
                }
            }
            if (!cand || cand == head || *(cand + 0x19) != 0u) return false;
            if (*reinterpret_cast<const int32_t*>(cand + 0x20) != prop_id) return false;
            const auto* holder = *reinterpret_cast<const uint8_t* const*>(cand + 0x28);
            if (!holder) return false;
            out_payload = holder + 0x08;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_prop_mipmap_seh(const uint8_t* layer, int32_t prop_id, const uint8_t*& out_mip) noexcept {
        out_mip = nullptr;
        const uint8_t* payload = nullptr;
        if (!find_prop_payload_seh(layer, prop_id, payload) || !payload) return false;
        __try {
            const auto* mip = *reinterpret_cast<const uint8_t* const*>(payload);
            if (!mip) return false;
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x70);
            if (!beg || end <= beg || (end - beg) > 32) return false;
            out_mip = mip;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_prop_point2i_seh(const uint8_t* layer, int32_t prop_id, int32_t& out_x, int32_t& out_y) noexcept {
        const uint8_t* payload = nullptr;
        if (!find_prop_payload_seh(layer, prop_id, payload) || !payload) return false;
        __try {
            out_x = *reinterpret_cast<const int32_t*>(payload + 0);
            out_y = *reinterpret_cast<const int32_t*>(payload + 4);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_prop_point2d_seh(const uint8_t* layer, int32_t prop_id, double& out_x, double& out_y) noexcept {
        const uint8_t* payload = nullptr;
        if (!find_prop_payload_seh(layer, prop_id, payload) || !payload) return false;
        __try {
            const double x = *reinterpret_cast<const double*>(payload + 0);
            const double y = *reinterpret_cast<const double*>(payload + 8);
            if (!std::isfinite(x) || !std::isfinite(y)) return false;
            out_x = x;
            out_y = y;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // PR 1D Gate G3 (I-PROP-TABLE): raw layer-color / tone inputs, verified against CSP 5.2.1.0 disassembly.
    //   PropID 0x000C int   Layer Color on            PWLayerRenderer::GetLayerColor 0x1425A97D0 via 0x1423D9B00
    //   PropID 0x000A color Layer Color  -> +0x54 sub_color   (0x1423DA960 -> SetSubColor 0x14349A710)
    //   PropID 0x000B color Sub Color    -> +0x60 main_color  (0x1423DB5A0 -> SetMainColor 0x14349A9F0), only
    //                       when ([layer+0x88]->+0x98 & 0x70) (offscreen has a color/gray plane; 0x141A46BD0)
    //   PropID 0x05DD {int expr, draw_black, draw_white} (0x1423DA530): Layer Color off && expr && !black &&
    //                       white -> sub_color = white
    //   PropID 0x05DE int   tone gate (0x1423DB6A0); PropID 0x05DC 32-byte tone spec (0x1423DB080 ->
    //                       SetToneParams 0x14349A7B0): {+0 tone_mode -> +0x6C, +4 draw_black -> +0x70,
    //                       +8 draw_white -> +0x74, +0xC -> +0x78, +0x10 color thr (PWColor) -> +0x7C,
    //                       +0x14 alpha thr -> +0x80, +0x18 -> +0x88, +0x1C alpha_threshold_en -> +0x84}
    //   PropID 0x05DF/0x05E0/0x05E1 mask-threshold source (0x1423D9BF0) -> +0x8C/+0x90
    //   [layer+0x160]&1 or PropID 0x14 (vector) enables the tone; [layer+0x168]&0x400 keeps it at mip LOD > 0.
    // Not part of PR 1D (stay Stock): PropID 0x0640 Show Mask Area ([+0x17C]&2) and passthrough / folder
    // Layer Color; Border / Tone / Extract Line effects live behind PropID 0x12C / cb50 (leaf_fx_unsupported).
    void read_colorize_inputs(const uint8_t* layer, LayerPod& p) const noexcept {
        gp::ColorizeInputs& c = p.cz;
        c = gp::ColorizeInputs{};
        auto* ml = const_cast<uint8_t*>(layer);
        int32_t iv = 0;
        if (fn_get_prop_int_(ml, 0x0C, &iv) != 0 && iv != 0) c.layer_color_on = true;
        if (c.layer_color_on && fn_get_prop_color_) {
            uint32_t raw[3]{};
            if (fn_get_prop_color_(ml, 0x0A, raw) != 0) {
                c.has_color_0a = true;
                for (int k = 0; k < 3; ++k) c.c0a[k] = static_cast<uint8_t>(raw[k] >> 24);
            }
            uint32_t raw_b[3]{};
            if (fn_get_prop_color_(ml, 0x0B, raw_b) != 0) {
                c.has_color_0b = true;
                for (int k = 0; k < 3; ++k) c.c0b[k] = static_cast<uint8_t>(raw_b[k] >> 24);
            }
        }
        const uint8_t* pl = nullptr;
        if (!c.layer_color_on && find_prop_payload_seh(layer, 0x5DD, pl) && pl) {
            int32_t t3[3]{};
            if (copy_bytes_seh(pl, t3, sizeof(t3))) {
                c.has_5dd = true; c.expr = t3[0]; c.expr_black = t3[1]; c.expr_white = t3[2];
            }
        }
        iv = 0;
        if (fn_get_prop_int_(ml, 0x5DE, &iv) != 0 && iv != 0) c.tone_on = true;
        if (c.tone_on && find_prop_payload_seh(layer, 0x5DC, pl) && pl) {
            int32_t t8[8]{};
            if (copy_bytes_seh(pl, t8, sizeof(t8))) {
                c.has_5dc = true;
                for (int k = 0; k < 8; ++k) c.tone[k] = t8[k];
            }
        }
        if (c.layer_color_on || c.tone_on || (c.has_5dd && c.expr != 0)) {
            iv = 0;
            const bool m5e0 = (fn_get_prop_int_(ml, 0x5E0, &iv) != 0 && iv != 0);
            iv = 0;
            const bool m5e1 = (fn_get_prop_int_(ml, 0x5E1, &iv) != 0 && iv == 1);
            c.mask_thr_src = m5e0 || m5e1;
        }
        uint32_t f160 = 0u, f168 = 0u, fmt88 = 0u, rbpp88 = 0u;
        if (read_u32_seh(layer + 0x160, f160)) c.flag160_1 = (f160 & 1u) != 0u;
        if (read_u32_seh(layer + 0x168, f168)) c.flag168_400 = (f168 & 0x400u) != 0u;
        const uint8_t* off88 = nullptr;
        p.inferred_rbpp = 4u;
        if (read_ptr_at_seh(layer + 0x88, off88) && off88 && read_u32_seh(off88 + 0x98, fmt88)) {
            c.fmt_has_color = (fmt88 & 0x70u) != 0u;
            if (read_u32_seh(off88 + 0xA0, rbpp88)) {
                p.inferred_rbpp = rbpp88;
            } else {
                const uint32_t cf = fmt88 & 0x70u;
                p.inferred_rbpp = (cf == 0x10u) ? 1u : ((cf == 0x20u || cf == 0x40u) ? 4u : 0u);
            }
        } else if (p.mipmap) {
            uint32_t l0_rbpp = 4u, l0_fmt = 0u;
            if (read_mipmap_l0_fmt_seh(p.mipmap, l0_fmt, l0_rbpp)) {
                p.inferred_rbpp = l0_rbpp;
                c.fmt_has_color = (l0_fmt & 0x70u) != 0u;
            }
        }
        c.is_vector  = p.is_vector;
        c.has_fx_12c = p.is_fx_prop;
        c.opacity    = static_cast<uint16_t>(std::min<uint32_t>(p.opacity, 256u));
        c.blend_mode = static_cast<uint8_t>(std::min<uint32_t>(p.blend_mode, 255u));
    }

    // PR 3A (Gate G5 C7): SetDrawToRender (0x1423E3780) render type PropID 0x1F (int) + its settings holder.
    void read_fill_identity(const uint8_t* layer, LayerPod& p) const noexcept {
        if (!fn_get_layer_prop_int_) return;
        auto* ml = const_cast<uint8_t*>(layer);
        int32_t t = 0;
        const bool has_t = fn_get_layer_prop_int_(ml, gp::kPropDrawToRenderType, &t) != 0;
        if (!has_t || (t != gp::kDrawTypeGradient && t != gp::kDrawTypeImageMat)) return;
        const int32_t pid = (t == gp::kDrawTypeGradient) ? gp::kPropGradationFill : gp::kPropImageMaterial;
        const uint8_t* payload = nullptr;
        const bool has_blob = find_prop_payload_seh(layer, pid, payload) && payload;
        p.fill_kind = gp::classify_fill_layer(true, t, has_blob && pid == gp::kPropGradationFill,
                                              has_blob && pid == gp::kPropImageMaterial);
        if (p.fill_kind == gp::FillKind::None) return;
        p.fill_type   = t;
        p.fill_holder = reinterpret_cast<uintptr_t>(payload) - 8u; // find_prop_payload_seh returns holder + 8
        uint64_t q = 0ULL;
        if (copy_bytes_seh(payload, &q, sizeof(q))) p.fill_payload0 = static_cast<uintptr_t>(q);
    }

    static bool read_mipmap_l0_fmt_seh(const uint8_t* mipmap, uint32_t& out_fmt, uint32_t& out_rbpp) noexcept {
        out_fmt = 0u; out_rbpp = 4u;
        if (!mipmap) return false;
        __try {
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
            if (!beg || end <= beg || !beg[0].ptr) return false;
            const auto* lvl0 = reinterpret_cast<const uint8_t*>(beg[0].ptr);
            const auto* off0 = *reinterpret_cast<const uint8_t* const*>(lvl0 + 0x68);
            if (!off0) return false;
            out_fmt  = *reinterpret_cast<const uint32_t*>(off0 + 0x98);
            out_rbpp = *reinterpret_cast<const uint32_t*>(off0 + 0xA0);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool has_distinct_two_masks_seh(const uint8_t* mask_c8, const uint8_t* mask_98) noexcept {
        if (!mask_c8 || !mask_98) return false;
        __try {
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mask_c8 + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mask_c8 + 0x70);
            if (beg && end > beg && beg[0].ptr) {
                const auto* lvl0 = reinterpret_cast<const uint8_t*>(beg[0].ptr);
                const auto* off0 = *reinterpret_cast<const uint8_t* const*>(lvl0 + 0x68);
                if (off0 == mask_98) return false; // +0x98 is Level-0 offscreen of +0xC8
            }
            const auto* m_mip = *reinterpret_cast<const uint8_t* const*>(mask_98 + 0xB8);
            if (!gp::mask98_is_distinct(reinterpret_cast<uintptr_t>(mask_c8), reinterpret_cast<uintptr_t>(m_mip))) {
                return false;
            }
            if (m_mip && beg && end > beg && beg[0].ptr) {
                const auto* mbeg = *reinterpret_cast<const BoostSharedPtr* const*>(m_mip + 0x68);
                const auto* mend = *reinterpret_cast<const BoostSharedPtr* const*>(m_mip + 0x70);
                if (mbeg && mend > mbeg && mbeg[0].ptr) {
                    const auto* off0_a = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(beg[0].ptr) + 0x68);
                    const auto* off0_b = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(mbeg[0].ptr) + 0x68);
                    if (off0_a && off0_a == off0_b) return false;
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static uint32_t pack_bad_fmt_diag(
        int32_t abpp, int32_t rbpp, int32_t bit1, int32_t tw, int32_t th,
        int32_t w, int32_t h, int32_t tx, int32_t ty, const void* te_beg, bool is_mask
    ) noexcept {
        uint32_t p = ((bit1 != 0 ? 1u : 0u) << 16) |
                     (static_cast<uint32_t>(abpp & 0xFF) << 8) |
                     static_cast<uint32_t>(rbpp & 0xFF);
        if (tw != 256 || th != 256)          p |= (1u << 24);
        if (w <= 0 || h <= 0 || tx <= 0 || ty <= 0) p |= (1u << 25);
        if (te_beg == nullptr)               p |= (1u << 26);
        if (is_mask)                         p |= (1u << 27);
        if (bit1 < 0 || bit1 > 1)            p |= (1u << 28);
        return p;
    }

    static uint32_t pack_cz_diag(const gp::ColorizeInputs& ci, gp::ColorizeVerdict v, bool is_lazy) noexcept {
        uint32_t p = static_cast<uint32_t>(v) & 3u;
        p |= (ci.rbpp & 0xFu) << 2;
        if (ci.layer_color_on)               p |= (1u << 6);
        if (ci.tone_on)                      p |= (1u << 7);
        p |= (static_cast<uint32_t>(ci.tone[0]) & 7u) << 8;
        if (ci.tone[7] != 0)                 p |= (1u << 11);
        if (ci.has_mask)                     p |= (1u << 12);
        if (ci.multi_mask)                   p |= (1u << 13);
        if (ci.mask_thr_src)                 p |= (1u << 14);
        if (ci.flag160_1)                    p |= (1u << 15);
        if (ci.flag168_400)                  p |= (1u << 16);
        if (ci.has_fx_12c)                   p |= (1u << 17);
        if (ci.has_5dd)                      p |= (1u << 18);
        if (is_lazy)                         p |= (1u << 19);
        p |= (static_cast<uint32_t>(ci.blend_mode) & 0xFFu) << 20;
        return p;
    }

    static bool copy_bytes_seh(const uint8_t* src, void* dst, size_t n) noexcept {
        __try {
            std::memcpy(dst, src, n);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_u32_seh(const uint8_t* addr, uint32_t& out) noexcept {
        out = 0u;
        __try {
            out = *reinterpret_cast<const uint32_t*>(addr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_layer_pod_seh(const uint8_t* layer, LayerPod& p) const noexcept {
        p = LayerPod{};
        if (!layer) return false;
        __try {
            p.vis        = *reinterpret_cast<const uint32_t*>(layer + 0x170);
            p.flags      = *reinterpret_cast<const uint32_t*>(layer + 0x168) & ~0x1000u;
            p.clip_flg   = *reinterpret_cast<const uint32_t*>(layer + 0x178);
            p.opacity    = *reinterpret_cast<const uint32_t*>(layer + 0x1A0);
            p.blend_mode = (*reinterpret_cast<const int32_t*>(layer + 0x1AC) != 0)
                         ? *reinterpret_cast<const uint32_t*>(layer + 0x1A8)
                         : *reinterpret_cast<const uint32_t*>(layer + 0x1A4);
            p.is_fld     = *reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags);
            p.layer_ox   = *reinterpret_cast<const int32_t*>(layer + 0x180) + *reinterpret_cast<const int32_t*>(layer + 0x188);
            p.layer_oy   = *reinterpret_cast<const int32_t*>(layer + 0x184) + *reinterpret_cast<const int32_t*>(layer + 0x18C);
            p.mask_ox    = *reinterpret_cast<const int32_t*>(layer + 0x190) + *reinterpret_cast<const int32_t*>(layer + 0x198);
            p.mask_oy    = *reinterpret_cast<const int32_t*>(layer + 0x194) + *reinterpret_cast<const int32_t*>(layer + 0x19C);
            p.ch_beg     = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
            p.ch_end     = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
            p.mipmap     = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
            p.chain_ctrl = *reinterpret_cast<const uintptr_t*>(layer + 0xC0);
            p.off88      = *reinterpret_cast<const void* const*>(layer + 0x88);
            p.mask_98    = *reinterpret_cast<const uint8_t* const*>(layer + 0x98);
            p.mask_c8    = *reinterpret_cast<const uint8_t* const*>(layer + 0xC8);
            p.cache_mipmap = p.mipmap;
            p.cache_ox     = p.layer_ox;
            p.cache_oy     = p.layer_oy;
            for (int k = 0; k < 8; ++k) p.off[k] = *reinterpret_cast<const int32_t*>(layer + 0x180 + 4 * k);

            auto* ml = const_cast<uint8_t*>(layer);
            fn_get_prop_int_(ml, 0x0C,  &p.prop_0c);
            fn_get_prop_int_(ml, 0x2E,  &p.prop_2e);
            fn_get_prop_int_(ml, 0x5DE, &p.prop_5de);
            fn_get_prop_int_(ml, 0x640, &p.prop_640);
            fn_get_prop_int_(ml, 0x7D0, &p.prop_7d0);
            fn_get_prop_int_(ml, 0x7DA, &p.prop_7da);
            fn_get_prop_int_(ml, 0x83F, &p.prop_83f);
            fn_get_prop_int_(ml, 0x840, &p.prop_840);
            if (fn_has_prop_(ml, 0x0A8C) != 0) {
                int32_t v_aa0 = 0;
                p.is_disabled_2d_camera = (fn_get_prop_int_(ml, 0x0AA0, &v_aa0) == 0 || v_aa0 == 0);
            }
            p.is_passthrough = (fn_is_passthrough_(ml) != 0);
            p.has_flag10     = (fn_has_flag_(ml, 0x10) != 0);
            if (p.has_flag10) {
                fn_get_prop_cb20_(ml, 0x20, &p.cb20);
                if (p.cb20 && fn_get_layer_prop_int_) fn_get_layer_prop_int_(ml, 0x21, &p.cb20_kind);
                if (paper_cb20_ && p.cb20 == paper_cb20_) {
                    uint32_t raw_col[3]{ 0xFF000000u, 0xFF000000u, 0xFF000000u };
                    fn_get_prop_color_(ml, 0x0A, raw_col);
                    p.paper_r = static_cast<uint8_t>(raw_col[0] >> 24);
                    p.paper_g = static_cast<uint8_t>(raw_col[1] >> 24);
                    p.paper_b = static_cast<uint8_t>(raw_col[2] >> 24);
                }
            }
            fn_get_prop_ptr_(ml, 0x50, &p.cb50);
            p.is_3d        = (fn_has_prop_(ml, 0x0191) != 0);
            p.is_vector    = (fn_has_prop_(ml, 0x0014) != 0);
            p.is_text      = (fn_has_prop_(ml, 0x00C8) != 0);
            p.has_prop_708 = (fn_has_prop_(ml, 0x0708) != 0);
            p.has_prop_709 = (fn_has_prop_(ml, 0x0709) != 0);
            p.flags160     = *reinterpret_cast<const uint32_t*>(layer + 0x160);
            if (!p.is_3d && !p.is_vector && !p.is_text) read_fill_identity(layer, p);
            // Only treat PropID 0x012C as an active layer effect when its shared_ptr payload is non-null
            // (cleared/toggled-off effects can leave a null 0x012C entry, verified in composite_tile_cache.hpp:2046).
            if (fn_has_prop_(ml, 0x012C) != 0) {
                BoostSharedPtr sp_fx{ nullptr, nullptr };
                const int32_t ok_fx = fn_get_prop_sp_(ml, 0x012C, &sp_fx);
                p.is_fx_prop = (ok_fx != 0 && sp_fx.ptr != nullptr);
                if (p.is_fx_prop) p.fx_info = reinterpret_cast<const uint8_t*>(sp_fx.ptr); // the layer keeps its own ref
                if (sp_fx.ptr || sp_fx.ctrl) fn_sp_dtor_(&sp_fx);
            }

            // Issue #113 (verified @ 0x1425FD800 -> 0x1423C8160, 0x1423C9910, 0x1424F71D0):
            // CSP sets PropID 0x083F = 1 on every active keyframed node AND on every descendant of an
            // active keyframed folder / Animation Folder / enabled 2D Camera (leaving 0x0840 == 0 on forced
            // children, and leaving 0x083F == 0 on disabled 2D Cameras). Read 0x0834 on 3D layers too,
            // and swap raster source to untransformed 0x0848/0x0854 whenever 0x083F != 0 so children of
            // keyframed folders are never double-transformed!
            const bool read_kf_props = (p.prop_83f != 0) || (p.prop_840 != 0 && !p.is_disabled_2d_camera);
            if (read_kf_props) {
                BoostSharedPtr sp_xf{ nullptr, nullptr };
                int32_t ok_xf = fn_get_prop_sp_(ml, 0x0834, &sp_xf);
                const bool from_0834 = (ok_xf != 0 && sp_xf.ptr != nullptr);
                bool from_0064 = false;
                bool from_0a8c = false;
                if (!from_0834 && !p.is_3d) {
                    if (sp_xf.ptr || sp_xf.ctrl) { fn_sp_dtor_(&sp_xf); sp_xf = { nullptr, nullptr }; }
                    ok_xf = fn_get_prop_sp_(ml, 0x0064, &sp_xf);
                    from_0064 = (ok_xf != 0 && sp_xf.ptr != nullptr);
                }
                if (!from_0834 && !from_0064 && !p.is_3d && !p.is_disabled_2d_camera) {
                    if (sp_xf.ptr || sp_xf.ctrl) { fn_sp_dtor_(&sp_xf); sp_xf = { nullptr, nullptr }; }
                    ok_xf = fn_get_prop_sp_(ml, 0x0A8C, &sp_xf);
                    from_0a8c = (ok_xf != 0 && sp_xf.ptr != nullptr);
                }
                if (ok_xf != 0 && sp_xf.ptr) {
                    const auto* xf = reinterpret_cast<const uint8_t*>(sp_xf.ptr);
                    const int32_t mode = *reinterpret_cast<const int32_t*>(xf + 0x10);
                    std::memcpy(p.kf_core,   xf + 0x40,  sizeof(p.kf_core));
                    std::memcpy(&p.kf_angle, xf + 0x258, sizeof(p.kf_angle));
                    std::memcpy(p.kf_submat, xf + 0x2B0, sizeof(p.kf_submat));
                    p.has_kf_xf    = true;
                    p.kf_from_0834 = from_0834;
                    p.kf_from_0064 = from_0064;
                    p.kf_from_0a8c = from_0a8c;
                    if ((mode == 0 || mode == 1) && p.kf_core[3] == 0.0) {
                        p.kf_is_affine = true;
                    } else if (mode == 2 && !p.is_3d) {
                        // PR 4 (verified read-only, CSP 5.2.1.0 per-tile dispatch 0x1425702F0): mode 2 with
                        // [xf+0xC0] != 0 rasterizes as a true dst->src homography (0x142570750 -> 0x14270FAE0)
                        // between the 2x2 grid [xf+0x28] ([0]=TL [1]=TR [2]=BL [3]=BR) and the source quad at
                        // +0x260/+0x270/+0x280/+0x290 (TL, TR, BR, BL). Mode 3 (B-spline grid) and bilinear /
                        // area filters keep the CspLazy RenderCache.
                        const int32_t c0   = *reinterpret_cast<const int32_t*>(xf + 0xC0);
                        const int32_t cols = *reinterpret_cast<const int32_t*>(xf + 0x1C);
                        const int32_t rows = *reinterpret_cast<const int32_t*>(xf + 0x20);
                        const uint8_t* gb  = *reinterpret_cast<const uint8_t* const*>(xf + 0x28);
                        const uint8_t* ge  = *reinterpret_cast<const uint8_t* const*>(xf + 0x30);
                        const gp::KfResampleFilter filt = gp::kf_resample_filter(
                            *reinterpret_cast<const int32_t*>(xf + 0x80), *reinterpret_cast<const int32_t*>(xf + 0x90));
                        if (c0 != 0 && cols == 2 && rows == 2 && gb && ge == gb + 4 * 24 &&
                            filt != gp::KfResampleFilter::Unsupported) {
                            const int grid_of[4] = { 0, 1, 3, 2 }; // TL, TR, BR, BL
                            double dqx[4], dqy[4], sqx[4], sqy[4];
                            for (int k = 0; k < 4; ++k) {
                                std::memcpy(&dqx[k], gb + grid_of[k] * 24 + 0, sizeof(double));
                                std::memcpy(&dqy[k], gb + grid_of[k] * 24 + 8, sizeof(double));
                                std::memcpy(&sqx[k], xf + 0x260 + k * 0x10 + 0, sizeof(double));
                                std::memcpy(&sqy[k], xf + 0x260 + k * 0x10 + 8, sizeof(double));
                            }
                            gp::LayerHomography3x3 hf{};
                            if (gp::homography_from_quads(sqx, sqy, dqx, dqy, hf) && !hf.is_affine()) {
                                std::memcpy(p.kf_h, hf.m, sizeof(p.kf_h));
                                p.kf_is_homography = true;
                                p.kf_h_nearest     = (filt == gp::KfResampleFilter::Nearest);
                            }
                        }
                    }
                }
                if (sp_xf.ptr || sp_xf.ctrl) fn_sp_dtor_(&sp_xf);

                // Bug A (KF_RenderL0 0x1423C7AF0..0x1423C7C24): PropID 0x0852 holds the keyframe bbox origin
                // (Rect4i topLeft) subtracted from PropID 0x0854 before applying 0x0834!
                p.has_0852 = read_prop_point2i_seh(layer, 0x0852, p.ox_852, p.oy_852);
                if (from_0a8c) {
                    // Bug B (Cam2D_1 0x1424F667F): PropID 0x0A96 holds the 2D Camera center offset (Point2d).
                    p.has_cam_0a96 = read_prop_point2d_seh(layer, 0x0A96, p.cam_0a96_x, p.cam_0a96_y);
                }

                // Verified @ 0x1423C3DC0 / 0x1423C3270 -> 0x1423C0E30 & KF_RenderL0/Mip (0x1423C78D0/0x1423C69B0):
                // when PropID 0x083F != 0, [layer + 0xB8] is CSP's disposable transformed render cache,
                // whereas PropID 0x0848 (or 0x006E when transforming via 0x0064) holds the untransformed
                // source PWOffscreenMipmap, and PropID 0x0854 holds its untransformed Point2i offset!
                if (!p.is_3d) {
                    const uint8_t* orig_mip = nullptr;
                    if (read_prop_mipmap_seh(layer, 0x0848, orig_mip) ||
                        (from_0064 && read_prop_mipmap_seh(layer, 0x006E, orig_mip))) {
                        p.mipmap   = orig_mip;
                        p.has_0848 = true;
                        int32_t orig_ox = 0, orig_oy = 0;
                        if (read_prop_point2i_seh(layer, 0x0854, orig_ox, orig_oy)) {
                            p.has_0854 = true;
                            p.ox_854   = orig_ox;
                            p.oy_854   = orig_oy;
                            p.layer_ox = orig_ox;
                            p.layer_oy = orig_oy;
                        }
                    }
                }
            }
            read_colorize_inputs(layer, p);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool validate_cached_surface_seh(const uint8_t* mipmap_or_off, bool is_mipmap, const gp::SurfaceDesc& sd) const noexcept {
        if (!mipmap_or_off || sd.num_levels == 0u || !sd.levels[0].valid) return false;
        __try {
            const uint8_t* off0 = nullptr;
            if (is_mipmap) {
                const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap_or_off + 0x68);
                const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap_or_off + 0x70);
                if (!beg || end <= beg || !beg[0].ptr) return false;
                const auto* lvl0 = reinterpret_cast<const uint8_t*>(beg[0].ptr);
                off0 = *reinterpret_cast<const uint8_t* const*>(lvl0 + 0x68);
            } else {
                off0 = mipmap_or_off;
            }
            if (off0 != reinterpret_cast<const uint8_t*>(sd.levels[0].offscreen)) return false;
            const int32_t w    = *reinterpret_cast<const int32_t*>(off0 + 0x60);
            const int32_t h    = *reinterpret_cast<const int32_t*>(off0 + 0x64);
            const int32_t abpp = *reinterpret_cast<const int32_t*>(off0 + 0x9C);
            const int32_t rbpp = *reinterpret_cast<const int32_t*>(off0 + 0xA0);
            const int32_t bit1 = *reinterpret_cast<const int32_t*>(off0 + 0xD0);
            const auto* te_b   = *reinterpret_cast<const uint8_t* const*>(off0 + 0x100);
            const uint32_t fsig = ((bit1 != 0 ? 1u : 0u) << 16) |
                                  (static_cast<uint32_t>(abpp & 0xFF) << 8) |
                                  static_cast<uint32_t>(rbpp & 0xFF);
            return (w == sd.levels[0].w && h == sd.levels[0].h &&
                    te_b == sd.levels[0].te_beg && fsig == sd.levels[0].format_sig);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    enum class OccScan : uint8_t { None = 0u, Bits = 1u, All = 2u };

    struct LazyReg {
        uintptr_t layer_ptr  = 0u;
        uintptr_t layer_ctrl = 0u;
        int32_t   ox = 0, oy = 0;
        uint8_t   flags = 0u;
        // E82 pose cache: pose_in (layer-level key inputs) is completed with the Level-0 facts and decided inside
        // register_surface_seh; a pre-decided pose_key / pose_fallback_key is copied as is.
        uint64_t  pose_key          = 0ULL;
        uint64_t  pose_fallback_key = 0ULL;
        const gp::PoseKeyInputs* pose_in = nullptr;
    };

    bool read_cache_levels(const uint8_t* mip, gp::SurfaceDesc& out) const noexcept {
        static constexpr size_t kOccCapBits = 65536u;
        try {
            if (occ_scratch_.size() < kOccCapBits / 64u) occ_scratch_.resize(kOccCapBits / 64u);
        } catch (...) {
            return false;
        }
        std::fill(occ_scratch_.begin(), occ_scratch_.end(), 0ULL);
        OccScan occ = OccScan::None;
        bool fb = false;
        out.stable_key = reinterpret_cast<uint64_t>(mip);
        out.lazy_flags = gp::kLazyAlwaysEnsure;
        return read_surface_levels_seh(mip, true, false, out, occ_scratch_.data(), kOccCapBits, occ, fb, true, nullptr);
    }

public:
    // E82 pose cache: register one lazy color surface (test seam for the LazyReg -> SurfaceDesc pose copy).
    bool debug_register_lazy(const uint8_t* mipmap, gp::SurfaceTable& table, gp::SurfaceId& out_sid,
                             uintptr_t layer_ptr, uintptr_t layer_ctrl, uint8_t flags,
                             const gp::PoseKeyInputs* pose_in) const noexcept {
        LazyReg lr{ layer_ptr, layer_ctrl, 0, 0, flags };
        lr.pose_in = pose_in;
        bool fb = false;
        pose_stats_ = PoseBuildStats{};
        return register_surface_seh(mipmap, true, false, table, out_sid, fb, false, nullptr, &lr, nullptr);
    }
private:

    // SEH-only half of surface registration: fills the POD level table + Level-0 occupancy bits into a
    // caller-provided buffer. Holds no C++ object with a destructor (MSVC forbids __try there), so the
    // immutable OccPyramid (shared_ptr) is built afterwards by register_surface_seh().
    bool read_surface_levels_seh(
        const uint8_t*   mipmap_or_off,
        bool             is_mipmap,
        bool             is_mask,
        gp::SurfaceDesc& sd,
        uint64_t*        occ_bits,
        size_t           occ_cap_bits,
        OccScan&         out_occ,
        bool&            out_format_bad,
        bool             lazy = false,
        uint32_t*        out_bad_fmt_pack = nullptr
    ) const noexcept {
        out_occ = OccScan::None;
        if (out_bad_fmt_pack) *out_bad_fmt_pack = 0u;
        __try {
            if (is_mipmap) {
                const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap_or_off + 0x68);
                const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap_or_off + 0x70);
                // Only the verified empty 0-tile grid below may drop a layer. A chain that is missing or half built
                // (a cel switch, a layer CSP is still creating) has unknown pixels: Stock draws it.
                out_format_bad = true;
                if (!beg || end <= beg) return false;
                const ptrdiff_t n = std::min<ptrdiff_t>(end - beg, static_cast<ptrdiff_t>(gp::kMaxLod + 1u));
                for (ptrdiff_t i = 0; i < n; ++i) {
                    if (!beg[i].ptr) break;
                    const auto* lvl = reinterpret_cast<const uint8_t*>(beg[i].ptr);
                    const auto* off = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
                    if (!off) break;
                    auto& li = sd.levels[sd.num_levels];
                    li.offscreen = off;
                    li.w         = *reinterpret_cast<const int32_t*>(off + 0x60);
                    li.h         = *reinterpret_cast<const int32_t*>(off + 0x64);
                    li.tiles_x   = *reinterpret_cast<const int32_t*>(off + 0x90);
                    li.tiles_y   = *reinterpret_cast<const int32_t*>(off + 0x94);
                    li.te_beg    = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
                    const int32_t abpp = *reinterpret_cast<const int32_t*>(off + 0x9C);
                    const int32_t rbpp = *reinterpret_cast<const int32_t*>(off + 0xA0);
                    const int32_t tw   = *reinterpret_cast<const int32_t*>(off + 0xC0);
                    const int32_t th   = *reinterpret_cast<const int32_t*>(off + 0xC4);
                    const int32_t bit1 = *reinterpret_cast<const int32_t*>(off + 0xD0);
                    const int32_t df   = *reinterpret_cast<const int32_t*>(off + 0xD8);
                    const uint8_t da   = (df != 0 && fn_get_def_alpha_) ? static_cast<uint8_t>(fn_get_def_alpha_(const_cast<uint8_t*>(off)) & 0xFF) : 0u;
                    li.def_fill   = da;
                    li.format_sig = ((bit1 != 0 ? 1u : 0u) << 16) |
                                    (static_cast<uint32_t>(abpp & 0xFF) << 8) |
                                    static_cast<uint32_t>(rbpp & 0xFF);
                    li.valid      = (li.w > 0 && li.h > 0 && li.tiles_x > 0 && li.tiles_y > 0 && tw == 256 && th == 256 && li.te_beg != nullptr);
                    const bool fmt_ok = is_mask ? is_e82_mask_format_supported(abpp, bit1)
                                                : is_e82_color_format_supported(abpp, rbpp, bit1);
                    if (i == 0) {
                        if (!li.valid) {
                            if (is_e82_empty_eager_color_offscreen(is_mask, lazy, li.w, li.h, li.tiles_x, li.tiles_y, tw, th, li.te_beg, da)) {
                                out_format_bad = false; // empty 0-tile eager color offscreen -> skip cleanly
                                return false;
                            }
                            if (out_bad_fmt_pack) {
                                *out_bad_fmt_pack = pack_bad_fmt_diag(abpp, rbpp, bit1, tw, th, li.w, li.h, li.tiles_x, li.tiles_y, li.te_beg, is_mask);
                            }
                            out_format_bad = true;
                            return false;
                        }
                        if (!fmt_ok) {
                            if (out_bad_fmt_pack) {
                                *out_bad_fmt_pack = pack_bad_fmt_diag(abpp, rbpp, bit1, tw, th, li.w, li.h, li.tiles_x, li.tiles_y, li.te_beg, is_mask);
                            }
                            out_format_bad = true;
                            return false;
                        }
                        sd.def_fill = da;
                    } else if (!fmt_ok) {
                        // Unsupported native mip level -> mark invalid so CspTileDataSource box-downsamples from L0.
                        li.valid = false;
                    }
                    ++sd.num_levels;
                }
            } else {
                const auto* off = mipmap_or_off;
                auto& li = sd.levels[0];
                li.offscreen = off;
                li.w         = *reinterpret_cast<const int32_t*>(off + 0x60);
                li.h         = *reinterpret_cast<const int32_t*>(off + 0x64);
                li.tiles_x   = *reinterpret_cast<const int32_t*>(off + 0x90);
                li.tiles_y   = *reinterpret_cast<const int32_t*>(off + 0x94);
                li.te_beg    = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
                const int32_t abpp = *reinterpret_cast<const int32_t*>(off + 0x9C);
                const int32_t rbpp = *reinterpret_cast<const int32_t*>(off + 0xA0);
                const int32_t tw   = *reinterpret_cast<const int32_t*>(off + 0xC0);
                const int32_t th   = *reinterpret_cast<const int32_t*>(off + 0xC4);
                const int32_t bit1 = *reinterpret_cast<const int32_t*>(off + 0xD0);
                const int32_t df   = *reinterpret_cast<const int32_t*>(off + 0xD8);
                const uint8_t da   = (df != 0 && fn_get_def_alpha_) ? static_cast<uint8_t>(fn_get_def_alpha_(const_cast<uint8_t*>(off)) & 0xFF) : 0u;
                li.def_fill   = da;
                li.format_sig = ((bit1 != 0 ? 1u : 0u) << 16) |
                                (static_cast<uint32_t>(abpp & 0xFF) << 8) |
                                static_cast<uint32_t>(rbpp & 0xFF);
                li.valid      = (li.w > 0 && li.h > 0 && li.tiles_x > 0 && li.tiles_y > 0 && tw == 256 && th == 256 && li.te_beg != nullptr);
                const bool fmt_ok = is_mask ? is_e82_mask_format_supported(abpp, bit1)
                                            : is_e82_color_format_supported(abpp, rbpp, bit1);
                if (!li.valid) {
                    if (is_e82_empty_eager_color_offscreen(is_mask, lazy, li.w, li.h, li.tiles_x, li.tiles_y, tw, th, li.te_beg, da)) {
                        out_format_bad = false;
                        return false;
                    }
                    if (out_bad_fmt_pack) {
                        *out_bad_fmt_pack = pack_bad_fmt_diag(abpp, rbpp, bit1, tw, th, li.w, li.h, li.tiles_x, li.tiles_y, li.te_beg, is_mask);
                    }
                    out_format_bad = true;
                    return false;
                }
                if (!fmt_ok) {
                    if (out_bad_fmt_pack) {
                        *out_bad_fmt_pack = pack_bad_fmt_diag(abpp, rbpp, bit1, tw, th, li.w, li.h, li.tiles_x, li.tiles_y, li.te_beg, is_mask);
                    }
                    out_format_bad = true;
                    return false;
                }
                sd.def_fill   = da;
                sd.num_levels = 1u;
            }
            if (sd.num_levels == 0u || !sd.levels[0].valid) { out_format_bad = true; return false; }
            out_format_bad = false;

            // Level-0 occupancy bits & pixel AABB (any canvas size: the pyramid is built by the caller)
            const auto& l0 = sd.levels[0];
            const auto* te_end = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(l0.offscreen) + 0x108);
            const size_t total_t = static_cast<size_t>(l0.tiles_x) * static_cast<size_t>(l0.tiles_y);
            const size_t avail_t = (te_end && te_end >= l0.te_beg) ? (static_cast<size_t>(te_end - l0.te_beg) / 0x48u) : 0u;
            int32_t min_tx = l0.tiles_x, min_ty = l0.tiles_y, max_tx = -1, max_ty = -1;
            // kLazyAlwaysEnsure layers (keyframed / ancestor-keyframed 3D, vector, text) may move into tiles
            // whose Level-0 entry is still unallocated+clean from an earlier frame -> never cull via L0 occ.
            if (sd.def_fill != 0u || (lazy && (sd.lazy_flags & gp::kLazyAlwaysEnsure) != 0u)) {
                sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = l0.w; sd.bbox_y1 = l0.h;
                out_occ = OccScan::All;
            } else if (avail_t >= total_t && occ_bits && total_t <= occ_cap_bits) {
                out_occ = OccScan::Bits;
                for (int32_t ty = 0; ty < l0.tiles_y; ++ty) {
                    for (int32_t tx = 0; tx < l0.tiles_x; ++tx) {
                        const int32_t idx = ty * l0.tiles_x + tx;
                        const uint8_t* te_i = l0.te_beg + static_cast<size_t>(idx) * 0x48u;
                        // I-LAZY-OCC: lazy surfaces are LOGICALLY occupied where a tile is allocated OR not
                        // yet valid/clean (dirty / unrasterized) -> never culled before tile_state().
                        if (*reinterpret_cast<const void* const*>(te_i + 0x38u) != nullptr ||
                            (lazy && !csp_tile_entry_is_clean(te_i))) {
                            occ_bits[static_cast<size_t>(idx) >> 6] |= (1ULL << (static_cast<size_t>(idx) & 63u));
                            if (tx < min_tx) min_tx = tx;
                            if (ty < min_ty) min_ty = ty;
                            if (tx > max_tx) max_tx = tx;
                            if (ty > max_ty) max_ty = ty;
                        }
                    }
                }
                if (max_tx >= min_tx && max_ty >= min_ty) {
                    sd.bbox_x0 = min_tx * 256;
                    sd.bbox_y0 = min_ty * 256;
                    sd.bbox_x1 = std::min<int32_t>(l0.w, (max_tx + 1) * 256);
                    sd.bbox_y1 = std::min<int32_t>(l0.h, (max_ty + 1) * 256);
                }
            } else {
                // TileEntry table shorter than the grid: conservatively treat every tile as occupied
                // (never cull pixels that may exist).
                sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = l0.w; sd.bbox_y1 = l0.h;
                out_occ = OccScan::All;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_format_bad = true;
            return false;
        }
    }

    bool register_surface_seh(
        const uint8_t*    mipmap_or_off,
        bool              is_mipmap,
        bool              is_mask,
        gp::SurfaceTable& table,
        gp::SurfaceId&    out_sid,
        bool&             out_format_bad,
        bool              allow_cache = false,
        uint64_t*         cache_hits = nullptr,
        const LazyReg*    lazy = nullptr,
        uint32_t*         out_bad_fmt_pack = nullptr
    ) const noexcept {
        out_sid = gp::SurfaceId{ 0u };
        out_format_bad = false;
        if (out_bad_fmt_pack) *out_bad_fmt_pack = 0u;
        if (!mipmap_or_off) return false;
        // Lazy surfaces are never served from / stored in surface_cache_: their logical occupancy (dirty
        // bits) changes without any Level-0 TileEntry-array change.
        if (lazy) allow_cache = false;

        const SurfaceCacheKey ckey{ reinterpret_cast<uintptr_t>(mipmap_or_off), is_mipmap ? 1u : 0u, is_mask ? 1u : 0u };
        if (allow_cache) {
            auto it = surface_cache_.find(ckey);
            if (it != surface_cache_.end() && validate_cached_surface_seh(mipmap_or_off, is_mipmap, it->second)) {
                out_sid = table.upsert(it->second); // shares the immutable OccPyramid (I-OCC-OWNED)
                if (cache_hits) ++(*cache_hits);
                return true;
            }
        }

        gp::SurfaceDesc sd{};
        sd.stable_key = reinterpret_cast<uint64_t>(mipmap_or_off);
        sd.is_mask    = is_mask;
        if (lazy) sd.lazy_flags = lazy->flags;

        // Size the bit scratch from the offscreen grid lazily: 64K tiles covers a 65535 px square canvas.
        static constexpr size_t kOccCapBits = 65536u;
        try {
            if (occ_scratch_.size() < kOccCapBits / 64u) occ_scratch_.resize(kOccCapBits / 64u);
        } catch (...) {
            out_format_bad = true; // out of memory: the surface exists, so it may not be skipped
            return false;
        }
        std::fill(occ_scratch_.begin(), occ_scratch_.end(), 0ULL);
        OccScan occ = OccScan::None;
        if (!read_surface_levels_seh(mipmap_or_off, is_mipmap, is_mask, sd, occ_scratch_.data(), kOccCapBits, occ, out_format_bad, lazy != nullptr, out_bad_fmt_pack)) {
            return false;
        }
        if (lazy) {
            sd.origin     = gp::SurfaceOrigin::CspLazy;
            sd.lazy_flags = static_cast<uint8_t>(lazy->flags | (occ == OccScan::All ? gp::kLazyFullCanvas : 0u));
            sd.layer_ptr  = lazy->layer_ptr;
            sd.layer_ctrl = lazy->layer_ctrl;
            sd.lazy_ox    = lazy->ox;
            sd.lazy_oy    = lazy->oy;
            // E82 pose cache (Section 4.1 / 4.2): animated 3D color caches get a pose key from the layer-level
            // inputs plus the Level-0 facts read above; the fallback is the last pose fully shown for this surface.
            uint64_t pk = lazy->pose_key;
            uint64_t fk = lazy->pose_fallback_key;
            if (lazy->pose_in && !is_mask) {
                gp::PoseKeyInputs in = *lazy->pose_in;
                in.cache_mipmap = reinterpret_cast<uintptr_t>(mipmap_or_off);
                in.l0_w         = sd.levels[0].w;
                in.l0_h         = sd.levels[0].h;
                in.format_sig   = sd.levels[0].format_sig;
                const gp::PoseKeyDecision dec = gp::decide_pose_key(in);
                pk = dec.pose_key;
                if (dec.mode == gp::PoseKeyMode::Frame) ++pose_stats_.mode_frame;
                if (dec.mode == gp::PoseKeyMode::Xf)    ++pose_stats_.mode_xf;
                if (dec.reject == gp::kPoseRejBypass)  ++pose_stats_.bypass;
                fk = 0ULL;
                if (pk != 0ULL && pose_ctx_.last_good) {
                    auto it = pose_ctx_.last_good->find(sd.stable_key);
                    if (it != pose_ctx_.last_good->end()) fk = it->second;
                }
            }
            if (pk != 0ULL && !is_mask) {
                sd.pose_key          = pk;
                sd.pose_fallback_key = (fk != gp::pose_page_key(sd.stable_key, pk)) ? fk : 0ULL;
                sd.lazy_flags        = static_cast<uint8_t>(sd.lazy_flags | gp::kLazyPoseKeyed);
                ++pose_stats_.layers;
            }
        }
        const int32_t tx0 = sd.levels[0].tiles_x;
        const int32_t ty0 = sd.levels[0].tiles_y;
        if (occ == OccScan::All) {
            sd.occ = gp::OccPyramid::all(tx0, ty0);
        } else if (occ == OccScan::Bits) {
            sd.occ = gp::OccPyramid::from_l0_bits(tx0, ty0, occ_scratch_.data());
        }
        // E82 pose hygiene (canonical design Section 4.2, I-POSE-DEMOTE): a pose that cannot be admitted is decided None
        // with kPoseRejNoRoom here, before any CSP call: the surface stays a plain always-ensure lazy surface this frame.
        if (lazy && lazy->pose_in && sd.is_pose_keyed() && pose_ctx_.admit &&
            pose_ctx_.admit(pose_ctx_.admit_ctx, sd) == gp::PoseAdmit::Demote) {
            const gp::PoseKeyDecision dd = gp::demote_pose_decision();
            sd.pose_key          = dd.pose_key;
            sd.pose_fallback_key = 0ULL;
            sd.lazy_flags        = static_cast<uint8_t>(sd.lazy_flags & ~gp::kLazyPoseKeyed);
            ++pose_stats_.no_room;
            if (pose_stats_.layers > 0u) --pose_stats_.layers;
        }

        try {
            if (allow_cache && surface_cache_.size() <= 4096u) {
                surface_cache_[ckey] = sd;
            }
            out_sid = table.upsert(sd);
        } catch (...) {
            out_format_bad = true;
            return false;
        }
        return true;
    }

    bool walk_root(void* root_layer, WalkState& ws) const {
        LayerPod rp{};
        if (!read_layer_pod_seh(reinterpret_cast<const uint8_t*>(root_layer), rp)) return false;
        if (!rp.ch_beg || rp.ch_end <= rp.ch_beg) return true;
        const ptrdiff_t nch = rp.ch_end - rp.ch_beg;
        if (nch < 0 || nch > 4096) { ws.scene->ineligible.feature_mask |= gp::kIneligSehFault; return false; }

        std::vector<BoostSharedPtr> children;
        if (!copy_children_seh(rp.ch_beg, nch, children)) return false;

        E82AncKfContext root_anc{};
        return walk_sibling_list(children, root_anc, 1, 0, ws);
    }

    static bool copy_children_pod_seh(const BoostSharedPtr* beg, ptrdiff_t n, BoostSharedPtr* dst) noexcept {
        __try {
            for (ptrdiff_t i = 0; i < n; ++i) {
                dst[i] = beg[i]; // ptr + control block (PR 1C ConsumedSp needs the ctrl)
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool copy_children_seh(const BoostSharedPtr* beg, ptrdiff_t n, std::vector<BoostSharedPtr>& out) noexcept {
        try {
            out.resize(static_cast<size_t>(n), BoostSharedPtr{ nullptr, nullptr });
        } catch (...) {
            return false;
        }
        return copy_children_pod_seh(beg, n, out.data());
    }

    // PR 4 (I-AHEAD-STATIC): records a STATIC CspLazy leaf of an inactive cel as a materialize-ahead candidate.
    // Pure (zero CSP calls). Anything frame-dependent -- own / inherited keyframes (0x0840 / 0x083F / ancestor
    // keyframes / 2D camera / Animation Folder transform), masks, effects, corrections, 0x5DE -- is never recorded,
    // because CSP's EnsureRendered bakes those for the ACTIVE frame only.
    void collect_ahead_candidate(const uint8_t* layer, uintptr_t layer_ctrl, const LayerPod& lp,
                                 const E82AncKfContext& anc_kf, WalkState& ws) const noexcept {
        if (!policy_.materialize_ahead_enabled() || ws.census_all_cels) return;
        if (ws.scene->ahead.size() >= gp::kAheadMaxCandidates) return;
        const bool leaf = !(lp.ch_beg && lp.ch_end > lp.ch_beg) && (lp.is_fld & 1u) == 0u;
        if (!leaf || layer_ctrl == 0u || lp.cache_mipmap == nullptr) return;
        if (lp.prop_840 != 0 || lp.prop_83f != 0 || anc_kf.anc_kf_active || !anc_kf.parent_xf.is_identity()) return;
        if (lp.is_disabled_2d_camera || lp.has_flag10 || lp.cb50 != nullptr || lp.is_fx_prop || lp.prop_5de != 0) return;
        if (gp::is_mask_enabled(lp.vis, lp.flags) && (lp.mask_c8 != nullptr || lp.mask_98 != nullptr)) return;
        gp::FeatureId f = gp::FeatureId::None;
        if (lp.is_3d)                                   f = gp::FeatureId::LazyStatic3D;
        else if (lp.is_vector || lp.is_text)            f = gp::FeatureId::LazyVectorText;
        else if (lp.fill_kind != gp::FillKind::None)    f = gp::FeatureId::LazyFillLayer;
        if (f == gp::FeatureId::None || policy_.effective(f) != gp::Rung::Lazy) return;
        for (const auto& e : ws.scene->ahead) if (e.layer_ptr == reinterpret_cast<uintptr_t>(layer)) return;
        gp::LazyLayerRef r{};
        r.layer_ptr  = reinterpret_cast<uintptr_t>(layer);
        r.layer_ctrl = layer_ctrl;
        r.cache_ptr  = reinterpret_cast<uintptr_t>(lp.cache_mipmap);
        r.feature    = f;
        r.flags      = 0u; // static by construction (kLazyAlwaysEnsure never set here)
        ws.scene->ahead.push_back(r);
    }

    bool walk_sibling_list(
        const std::vector<BoostSharedPtr>& siblings,
        const E82AncKfContext&             anc_kf,
        int                                depth,
        int                                scope_depth,
        WalkState&                         ws,
        bool                               in_inactive_cel = false
    ) const {
        if (depth > static_cast<int>(gp::kMaxTreeDepth) ||
            scope_depth >= static_cast<int>(gp::kMaxStack) - 1) {
            ws.scene->ineligible.feature_mask |= gp::kIneligDeepNesting;
            ws.scene->ineligible.reject_branch = 1u;
            ws.scene->ineligible.reject_depth  = static_cast<uint16_t>(depth);
            return false;
        }

        const size_t n = siblings.size();
        // CSP draws nothing of a layer clipped to a base that is hidden or has no pixels. A dropped base must take its
        // clipped siblings with it: left in the list they would attach to the next lower layer that survived.
        bool clip_base_dropped = false;
        bool clip_base_off_frame = false; // ... because it is a cel of another frame
        for (size_t i = 0u; i < n; ++i) {
            const uint8_t* layer = reinterpret_cast<const uint8_t*>(siblings[i].ptr);
            const uintptr_t layer_ctrl = reinterpret_cast<uintptr_t>(siblings[i].ctrl);
            if (!layer) continue;
            if (--(*ws.budget) < 0) { ws.scene->ineligible.feature_mask |= gp::kIneligDeepNesting; return false; }
            ++(*ws.layers_total);

            LayerPod lp{};
            if (!read_layer_pod_seh(layer, lp)) {
                ws.scene->ineligible.feature_mask |= gp::kIneligSehFault;
                return false;
            }

            const bool clipped_to_below = (lp.clip_flg & 1u) != 0u;
            if (!clipped_to_below) {
                clip_base_dropped = clip_base_off_frame = false;
            } else if (clip_base_dropped) {
                if (clip_base_off_frame && (lp.vis & 1u) != 0u && !in_inactive_cel && (lp.flags & 0x310000u) == 0u) {
                    // This frame's cel is set to clip to a cel that belongs to another frame. Nobody has checked what CSP
                    // shows then, so CSP draws it.
                    ws.scene->ineligible.feature_mask |= gp::kIneligUnsupportedMode;
                    ws.scene->ineligible.first_layer   = reinterpret_cast<uint64_t>(layer);
                    ws.scene->ineligible.reject_branch = 12u;
                    return false;
                }
                continue;
            }
            auto drop_layer = [&]() noexcept { if (!clipped_to_below) clip_base_dropped = true; };

            if ((lp.vis & 1u) == 0u) { drop_layer(); continue; }
            bool excluded = false;
            for (int k = 0; k < ws.excl_count; ++k) {
                if (lp.prop_2e == ws.excl_keys[k]) { excluded = true; break; }
            }
            if (excluded && ws.proof_disp_check && (lp.prop_2e == 2 || lp.prop_2e == 3)) {
                // PR 2B (Gate G5 C2): CSP re-composites this display-only layer on its proof pass.
                ws.scene->ineligible.feature_mask  |= gp::kIneligColorProof;
                ws.scene->ineligible.first_layer    = reinterpret_cast<uint64_t>(layer);
                ws.scene->ineligible.reject_branch  = 11u;
                ws.scene->ineligible.reject_feature = static_cast<uint8_t>(gp::FeatureId::ColorProofView);
                return false;
            }
            if (excluded) { drop_layer(); continue; }
            // Verified @ 0x1425ACCA3 -> 0x1424E2B70: skip File Object / Light Table / Frame layers
            // with PropID 0x07DA != 0 unconditionally (even when hide_draft == 0) so LazyFillLayer
            // never materializes CSP-skipped layers onto the canvas.
            if (gp::is_layer_hidden_by_7da(lp.prop_7da, ws.hide_draft, lp.has_prop_708, lp.has_prop_709)) { drop_layer(); continue; }

            const bool inactive_cel = in_inactive_cel || ((lp.flags & 0x310000u) != 0u);
            if (inactive_cel && !ws.census_all_cels) {
                collect_ahead_candidate(layer, layer_ctrl, lp, anc_kf, ws); // PR 4 (pure: zero CSP calls)
                drop_layer();
                if (!clipped_to_below) clip_base_off_frame = true;
                continue;
            }

            const ptrdiff_t nch = (lp.ch_beg && lp.ch_end > lp.ch_beg) ? (lp.ch_end - lp.ch_beg) : 0;
            const bool is_folder = (nch > 0) || ((lp.is_fld & 1u) != 0u);
            const bool is_paper  = lp.has_flag10 && paper_cb20_ && (lp.cb20 == paper_cb20_);

            const bool mask_on     = gp::is_mask_enabled(lp.vis, lp.flags);
            const bool is_anim_fld = is_folder && (lp.prop_7d0 != 0);
            E82NodeKfInputs kf_in{};
            kf_in.is_folder             = is_folder;
            kf_in.is_paper              = is_paper;
            kf_in.is_special_lazy       = (lp.is_3d || lp.is_vector || lp.is_text);
            kf_in.is_anim_folder        = is_anim_fld;
            kf_in.is_disabled_2d_camera = lp.is_disabled_2d_camera;
            kf_in.inactive_cel          = inactive_cel;
            kf_in.mask_on               = mask_on && (lp.mask_c8 != nullptr || lp.mask_98 != nullptr);
            kf_in.prop_840              = (lp.prop_840 != 0);
            kf_in.prop_83f              = (lp.prop_83f != 0);
            kf_in.has_kf_xf             = lp.has_kf_xf;
            kf_in.kf_from_0834          = lp.kf_from_0834;
            kf_in.kf_from_0064          = lp.kf_from_0064;
            kf_in.kf_from_0a8c          = lp.kf_from_0a8c;
            kf_in.kf_is_affine          = lp.kf_is_affine;
            kf_in.kf_is_homography      = lp.kf_is_homography && !lp.kf_from_0a8c && policy_.homography_enabled();
            if (kf_in.kf_is_homography) std::memcpy(kf_in.local_h.m, lp.kf_h, sizeof(lp.kf_h));
            kf_in.has_0848              = lp.has_0848;
            kf_in.has_0852              = lp.has_0852;
            kf_in.ox_852                = lp.ox_852;
            kf_in.oy_852                = lp.oy_852;
            kf_in.has_0854              = lp.has_0854;
            kf_in.ox_854                = lp.ox_854;
            kf_in.oy_854                = lp.oy_854;
            kf_in.pos_x                 = lp.off[0];
            kf_in.pos_y                 = lp.off[1];
            kf_in.cache_off_x           = lp.off[2];
            kf_in.cache_off_y           = lp.off[3];
            if (lp.has_kf_xf && lp.kf_is_affine) {
                const LayerAffine2x3 raw_xf = LayerAffine2x3::from_csp_resizable_info(lp.kf_core, lp.kf_angle, lp.kf_submat);
                if (lp.kf_from_0a8c) {
                    // Bug B (Cam2D_1 0x1424F6610): 2D Camera 0x0A8C is camera->canvas; invert to canvas->camera
                    // and add (PropID(0x0A96) - 0.5 * canvas_wh) when 0x0A96 is present.
                    LayerAffine2x3 cam_inv{};
                    if (raw_xf.invert(cam_inv)) {
                        if (lp.has_cam_0a96) {
                            cam_inv.tx += lp.cam_0a96_x - 0.5 * static_cast<double>(ws.scene->canvas_w);
                            cam_inv.ty += lp.cam_0a96_y - 0.5 * static_cast<double>(ws.scene->canvas_h);
                        }
                        kf_in.local_xf = cam_inv;
                    } else {
                        kf_in.kf_is_affine = false;
                    }
                } else {
                    kf_in.local_xf = raw_xf;
                }
            }
            const E82NodeKfResult kf_res = resolve_e82_node_kf_state(kf_in, anc_kf);

            // ---- Single rejection site: gp::plan_layer (gp_lower.hpp) ----
            gp::LayerFacts facts{};
            facts.stage            = gp::PlanStage::Header;
            facts.is_folder        = is_folder;
            facts.is_paper         = is_paper;
            facts.inactive_cel     = inactive_cel;
            facts.has_layer_fx_5de   = (lp.prop_5de != 0);
            facts.folder_layer_color = is_folder && lp.cz.layer_color_on; // PR 1D: folder Layer Color -> Stock
            facts.folder_kf_mask     = kf_res.facts_folder_kf_mask;       // Issue #113: keyframed folder mask -> Stock
            facts.has_prop_640     = (lp.prop_640 != 0);
            facts.is_3d            = lp.is_3d;
            facts.is_vector        = lp.is_vector;
            facts.is_text          = lp.is_text;
            facts.is_correction    = lp.has_flag10 && !is_folder && !is_paper && lp.cb20 != nullptr;
            // PR 2A (Gate G4): only kind 0x0D with Correction::Cb20 is a tonal correction (OpCode::Adjust).
            facts.correction_tonal = facts.is_correction && lp.cb20_kind == gp::kCb20KindTonal &&
                                     correction_cb20_ != nullptr && lp.cb20 == correction_cb20_;
            // Skip non-visual Audio/Guide tracks BEFORE checking keyframes/blend!
            facts.is_nonvisual     = !is_folder && !is_paper && !lp.mipmap && !lp.off88 && !lp.mask_98 && !lp.mask_c8 &&
                                     !lp.has_flag10 && lp.cb50 == nullptr && !lp.is_fx_prop;
            facts.has_keyframes    = kf_res.facts_has_keyframes;
            facts.kf_affine_ok     = kf_res.facts_kf_affine_ok;
            facts.kf_homography_ok = kf_res.facts_kf_homography_ok; // PR 4
            facts.blend_supported  = gp::is_blend_mode_supported(lp.blend_mode);
            facts.blend_mode       = static_cast<uint8_t>(std::min<uint32_t>(lp.blend_mode, 255u));
            facts.has_enabled_mask = kf_in.mask_on;
            facts.fill_kind        = lp.fill_kind;                               // PR 3A
            facts.fill_animated    = (lp.prop_840 != 0) || (lp.prop_83f != 0) || !kf_res.node_xf.is_identity() || kf_res.has_node_h; // own / inherited keyframes or 2D camera
            auto pack_rej_flags = [&](bool is_lz, bool lz_mask, bool wxf) noexcept -> uint32_t {
                uint32_t fl = 0u;
                if (ws.census_all_cels)      fl |= (1u << 0);
                if (inactive_cel)            fl |= (1u << 1);
                if (in_inactive_cel)         fl |= (1u << 2);
                if (is_folder)               fl |= (1u << 3);
                if (is_paper)                fl |= (1u << 4);
                if (lp.is_3d)                fl |= (1u << 5);
                if (lp.is_vector)            fl |= (1u << 6);
                if (lp.is_text)              fl |= (1u << 7);
                if (lp.cb50 != nullptr)      fl |= (1u << 8);
                if (lp.cb50 && layer_fx_cb50_ && lp.cb50 == layer_fx_cb50_) fl |= (1u << 9);
                if (lp.is_fx_prop)           fl |= (1u << 10);
                if (lp.prop_5de != 0)        fl |= (1u << 11);
                if (lp.prop_0c != 0)         fl |= (1u << 12);
                if (lp.prop_840 != 0)        fl |= (1u << 13);
                if (lp.kf_from_0834)         fl |= (1u << 14);
                if (lp.cache_mipmap != nullptr) fl |= (1u << 15);
                if (layer_ctrl != 0u)        fl |= (1u << 16);
                if (mask_on)                 fl |= (1u << 17);
                if (lp.mask_c8 != nullptr)   fl |= (1u << 18);
                if (lp.mask_98 != nullptr)   fl |= (1u << 19);
                if (lz_mask)                 fl |= (1u << 20);
                if (mask_materializer_ok_)   fl |= (1u << 21);
                if (wxf)                     fl |= (1u << 22);
                if (!anc_kf.parent_xf.is_identity()) fl |= (1u << 23);
                if (is_lz)                   fl |= (1u << 24);
                if (lp.prop_83f != 0)        fl |= (1u << 25);
                if (lp.has_0848)             fl |= (1u << 26);
                if (anc_kf.in_anim_folder || is_anim_fld) fl |= (1u << 27);
                if (lp.is_disabled_2d_camera) fl |= (1u << 28);
                if (anc_kf.anc_kf_active)    fl |= (1u << 29);
                if (lp.fill_kind != gp::FillKind::None) fl |= (1u << 30); // PR 3A fill layer
                return fl;
            };
            auto apply_plan = [&](const gp::LayerPlan& pl, uint8_t branch, bool is_lz = false, bool lz_mask = false, bool wxf = false,
                                  uint32_t fmt_pack = 0u, uint32_t cz_pack = 0u) noexcept -> void {
                ws.scene->ineligible.feature_mask       |= pl.inelig;
                ws.scene->ineligible.blend_mask         |= pl.blend_mask;
                ws.scene->ineligible.first_layer         = reinterpret_cast<uint64_t>(layer);
                ws.scene->ineligible.reject_branch       = branch;
                ws.scene->ineligible.reject_feature      = static_cast<uint8_t>(pl.feature);
                ws.scene->ineligible.reject_depth        = static_cast<uint16_t>(depth);
                ws.scene->ineligible.reject_layer_flags  = pack_rej_flags(is_lz, lz_mask, wxf);
                ws.scene->ineligible.reject_is_fld       = lp.is_fld;
                ws.scene->ineligible.reject_blend        = lp.blend_mode;
                ws.scene->ineligible.reject_fmt_pack     = fmt_pack;
                ws.scene->ineligible.reject_cz_pack      = cz_pack;
                const uintptr_t cb50_u = reinterpret_cast<uintptr_t>(lp.cb50);
                ws.scene->ineligible.reject_cb50_rva     = (cb50_u >= exe_base_ && (cb50_u - exe_base_) < 0x20000000u)
                    ? static_cast<uint32_t>(cb50_u - exe_base_) : 0u;
            };
            gp::LayerPlan plan = gp::plan_layer(facts, policy_);
            if (plan.rejected()) { apply_plan(plan, 1u); return false; }
            if (plan.skipped()) { drop_layer(); continue; }
            // An effect on a folder (or paper) is drawn around its finished content. No GPU rung does that, and the
            // leaf-effect check below never sees a folder: refuse here instead of drawing it without its effect.
            if ((is_folder || is_paper) && lp.is_fx_prop) {
                gp::LayerPlan r{};
                r.action  = gp::PlanAction::Reject;
                r.feature = is_folder ? gp::FeatureId::FolderLayerFx : gp::FeatureId::LeafLayerFx;
                r.inelig  = gp::kIneligLayerFx5DE;
                apply_plan(r, 1u);
                return false;
            }
            const bool      is_lazy   = plan.lazy();
            const gp::FeatureId lazy_feat = is_lazy ? plan.feature : gp::FeatureId::None;
            auto reject_lazy = [&](uint8_t branch, bool lz_mask = false) noexcept -> bool {
                gp::LayerPlan r{};
                r.action  = gp::PlanAction::Reject;
                r.feature = lazy_feat;
                r.inelig  = gp::feature_inelig_bit(lazy_feat);
                apply_plan(r, branch, is_lazy, lz_mask, false);
                return false;
            };
            if ((plan.xform == gp::XformKind::Homography && (!kf_res.has_node_h || is_lazy)) ||
                (plan.xform == gp::XformKind::RenderCache && !is_lazy)) {
                // PR 4: Homography only with a decoded, invertible projective node map on an eager leaf.
                // RenderCache is only representable through a CspLazy surface.
                gp::LayerPlan r{};
                r.action  = gp::PlanAction::Reject;
                r.feature = gp::FeatureId::NonAffineKeyframe;
                r.inelig  = gp::kIneligMeshKeyframe;
                apply_plan(r, 8u, is_lazy, false, false);
                return false;
            }
            const bool lazy_mask = is_lazy && plan.xform == gp::XformKind::RenderCache && mask_on &&
                                   (lp.mask_c8 != nullptr || lp.mask_98 != nullptr);
            // Lazy layers are leaf rasters over CSP's [layer+0xB8] cache. During census of inactive cels,
            // CSP may not have allocated [layer+0xB8] yet — defer cache_mipmap/mask_materializer checks
            // until that cel becomes active (EnsureRendered/EnsureMask run on the UI thread at paint time).
            if (is_lazy && (is_folder || is_paper || layer_ctrl == 0u || (!inactive_cel && !lp.cache_mipmap))) {
                return reject_lazy(2u, lazy_mask);
            }
            if (!inactive_cel && lazy_mask && (!lp.mask_c8 || !mask_materializer_ok_)) {
                return reject_lazy(3u, lazy_mask);
            }

            LayerAffine2x3 node_xf = kf_res.node_xf;
            if (is_lazy && plan.xform == gp::XformKind::RenderCache && kf_res.clear_lazy_node_xf) {
                // CSP's 0x1423C9910 bakes either this layer's cumulative 0x0834 or the enclosing Animation
                // Folder's 0x0834 directly into [+0xB8]/[+0xC8] during EnsureRendered/EnsureMask.
                node_xf = LayerAffine2x3::identity();
            }

            if (inactive_cel) {
                if (is_folder && nch > 0) {
                    std::vector<BoostSharedPtr> sub_ch;
                    if (!copy_children_seh(lp.ch_beg, nch, sub_ch)) return false;
                    if (!walk_sibling_list(sub_ch, kf_res.child_ctx, depth + 1, scope_depth, ws, /*in_inactive_cel=*/true)) return false;
                } else if (!is_folder && !is_paper) {
                    // Static leaf eligibility check for inactive cels / children of inactive cel folders
                    // without registering surfaces or inflating layers_visible (I-CENSUS-PURE).
                    const bool is_special_lazy = is_lazy && (lp.is_vector || lp.is_text || lp.is_3d);
                    facts.stage = gp::PlanStage::Leaf;
                    facts.leaf_fx_unsupported = is_special_lazy
                        ? lp.is_fx_prop
                        : ((lp.cb50 != nullptr)
                            ? !(layer_fx_cb50_ && lp.cb50 == layer_fx_cb50_ && !lp.is_fx_prop)
                            : lp.is_fx_prop);
                    if (facts.leaf_fx_unsupported) {
                        // PR 3B: census eligibility of an effect leaf (pure classification, zero CSP calls).
                        gp::FxInfoParams prm{};
                        uint64_t fk = 0ULL;
                        const bool anim = facts.has_keyframes || facts.fill_animated || !node_xf.is_identity();
                        facts.fx_proxy = classify_proxy_fx(lp, is_lazy, mask_on && (lp.mask_c8 != nullptr || lp.mask_98 != nullptr),
                                                           (lp.clip_flg & 1u) != 0u, anim, ws.renderer_flags, prm, fk);
                    }
                    facts.has_color_mipmap = true;
                    facts.color_registered = true;
                    facts.color_format_bad = false;
                    plan = gp::plan_layer(facts, policy_);
                    if (plan.rejected()) { apply_plan(plan, 6u, is_lazy, lazy_mask, !node_xf.is_identity()); return false; }

                    facts.stage            = gp::PlanStage::Final;
                    facts.has_world_xform  = !node_xf.is_identity();
                    facts.has_world_homography = kf_res.has_node_h; // PR 4
                    facts.has_mask_surface = mask_on && (lp.mask_c8 != nullptr || lp.mask_98 != nullptr);
                    facts.lazy_feature     = lazy_feat;
                    uint32_t cz_pack = 0u;
                    {
                        gp::ColorizeInputs ci = lp.cz;
                        ci.rbpp       = lp.inferred_rbpp;
                        ci.has_mask   = facts.has_mask_surface;
                        ci.multi_mask = mask_on && has_distinct_two_masks_seh(lp.mask_c8, lp.mask_98);
                        gp::ColorizeSpec cz{};
                        const gp::ColorizeVerdict v = facts.fx_proxy == gp::FxProxyVerdict::Proxy
                            ? gp::ColorizeVerdict::Plain   // PR 3B: CSP's CompositeLayerFx bakes the Layer Color itself
                            : gp::resolve_colorize(ci, cz);
                        cz_pack = pack_cz_diag(ci, v, is_lazy);
                        if (is_lazy && v != gp::ColorizeVerdict::Plain) {
                            gp::LayerPlan r{};
                            r.action = gp::PlanAction::Reject;
                            r.inelig = gp::kIneligLayerFx5DE;
                            apply_plan(r, 7u, is_lazy, lazy_mask, facts.has_world_xform, 0u, cz_pack);
                            return false;
                        }
                        facts.colorize_verdict = v;
                        facts.colorize_tone    = ci.tone_on;
                        facts.colorize_tint    = ci.layer_color_on ||
                                                 (ci.has_5dd && ci.expr != 0 && ci.expr_black == 0 && ci.expr_white != 0);
                        facts.colorize_mono    = (ci.rbpp == 0u);
                    }
                    plan = gp::plan_layer(facts, policy_);
                    if (plan.rejected()) { apply_plan(plan, 7u, is_lazy, lazy_mask, facts.has_world_xform, 0u, cz_pack); return false; }
                }
                continue;
            }

            ++(*ws.layers_visible);

            // I-MASK-UNIQ: masks only when enabled ([+0x170]&2 && !([+0x168]>>17 & 1)); [layer+0xC8] is the
            // LayerLayerMaskMipmap itself (verified @ 0x142340F2B); [layer+0x98] (-> +0xB8 mipmap) is the
            // legacy fallback and only kept as a secondary slot when it resolves to a DIFFERENT surface.
            gp::SurfaceId m0_sid{ 0u }, m1_sid{ 0u };
            bool mask_fmt_bad = false;
            uint32_t mask_bad_fmt = 0u;
            int32_t lazy_mox = lp.mask_ox, lazy_moy = lp.mask_oy;
            const uint8_t lazy_flags = kf_res.lazy_always_ensure ? gp::kLazyAlwaysEnsure : 0u;
            if (lazy_mask) {
                // [layer+0xC8] placed exactly where EnsureMask puts it ([+0x180] + [+0x190] + [+0x198]).
                lazy_mox = gp::lazy_mask_origin(lp.off[0], lp.off[2], lp.off[4], lp.off[6]);
                lazy_moy = gp::lazy_mask_origin(lp.off[1], lp.off[3], lp.off[5], lp.off[7]);
                LazyReg lr{ reinterpret_cast<uintptr_t>(layer), layer_ctrl, lazy_mox, lazy_moy, gp::kLazyAlwaysEnsure };
                bool fb = false;
                if (!register_surface_seh(lp.mask_c8, true, true, *ws.surfaces, m0_sid, fb, false, nullptr, &lr, &mask_bad_fmt)) {
                    if (fb) mask_fmt_bad = true; else return reject_lazy(4u, lazy_mask);
                }
            } else if (mask_on) {
                if (lp.mask_c8) {
                    bool fb = false;
                    if (!register_surface_seh(lp.mask_c8, true, true, *ws.surfaces, m0_sid, fb, ws.allow_surf_cache, ws.surf_cache_hits, nullptr, &mask_bad_fmt) && fb) {
                        mask_fmt_bad = true;
                    }
                }
                if (lp.mask_98 && !mask_fmt_bad) {
                    const auto* sd0 = m0_sid.valid() ? ws.surfaces->get(m0_sid) : nullptr;
                    if (sd0 && sd0->num_levels > 0u && sd0->levels[0].offscreen == lp.mask_98) {
                        ++ws.scene->mask_dups; // +0x98 IS level-0 PWOffscreen of +0xC8 mipmap
                    } else {
                        const uint8_t* m_mip = nullptr;
                        if (!read_ptr_at_seh(lp.mask_98 + 0xB8, m_mip)) return false;
                        if (gp::mask98_is_distinct(reinterpret_cast<uintptr_t>(lp.mask_c8), reinterpret_cast<uintptr_t>(m_mip))) {
                            bool fb = false;
                            if (!register_surface_seh(m_mip ? m_mip : lp.mask_98, m_mip != nullptr, true, *ws.surfaces, m1_sid, fb, ws.allow_surf_cache, ws.surf_cache_hits, nullptr, &mask_bad_fmt) && fb) {
                                mask_fmt_bad = true;
                            }
                        } else {
                            ++ws.scene->mask_dups; // +0x98 -> +0xB8 is the same mipmap as +0xC8
                        }
                    }
                }
                if (gp::dedup_mask_ids(m0_sid.v, m1_sid.v)) {
                    ++ws.scene->mask_dups;
                } else if (m0_sid.valid() && m1_sid.valid()) {
                    const auto* sd0 = ws.surfaces->get(m0_sid);
                    const auto* sd1 = ws.surfaces->get(m1_sid);
                    if (sd0 && sd1 && sd0->num_levels > 0u && sd1->num_levels > 0u &&
                        sd0->levels[0].offscreen && sd0->levels[0].offscreen == sd1->levels[0].offscreen) {
                        m1_sid = gp::SurfaceId{ 0u };
                        ++ws.scene->mask_dups;
                    }
                }
            }
            facts.stage           = gp::PlanStage::Masks;
            facts.mask_format_bad = mask_fmt_bad;
            plan = gp::plan_layer(facts, policy_);
            if (plan.rejected()) { apply_plan(plan, 5u, is_lazy, lazy_mask, false, mask_bad_fmt, 0u); return false; }
            if (is_paper || is_folder) ws.scene->rung_mask |= (1u << static_cast<uint32_t>(plan.rung));

            const uint16_t eff_op = static_cast<uint16_t>(std::min<uint32_t>(lp.opacity, 256u));
            const uint8_t  cflag  = ((lp.clip_flg & 1u) != 0u) ? gp::kNodeClipped : 0u;

            if (is_paper) {
                gp::LayerState ls{};
                ls.layer_id  = reinterpret_cast<uint64_t>(layer);
                ls.kind      = gp::NodeKind::Paper;
                ls.blend     = static_cast<uint8_t>(lp.blend_mode);
                ls.opacity   = eff_op;
                ls.flags     = cflag;
                ls.mask[0]   = m0_sid;
                ls.mask[1]   = m1_sid;
                ls.mox       = lp.mask_ox;
                ls.moy       = lp.mask_oy;
                ls.paper_bgr = static_cast<uint32_t>(lp.paper_b) |
                               (static_cast<uint32_t>(lp.paper_g) << 8) |
                               (static_cast<uint32_t>(lp.paper_r) << 16);
                ws.scene->layers.push_back(ls);
                continue;
            }

            if (is_folder) {
                const bool isolated     = !lp.is_passthrough;
                const bool pass_scoped  = lp.is_passthrough && (eff_op < 256u || m0_sid.valid() || m1_sid.valid() || cflag != 0u);
                const bool pushes_scope = isolated || pass_scoped;
                const size_t fidx = ws.scene->layers.size();
                gp::LayerState ls{};
                ls.layer_id = reinterpret_cast<uint64_t>(layer);
                ls.kind     = isolated ? gp::NodeKind::FolderIsolated
                            : (pass_scoped ? gp::NodeKind::FolderPassthrough : gp::NodeKind::FolderInline);
                ls.blend    = static_cast<uint8_t>(lp.blend_mode);
                ls.opacity  = eff_op;
                ls.flags    = cflag;
                ls.mask[0]  = m0_sid;
                ls.mask[1]  = m1_sid;
                ls.mox      = lp.mask_ox;
                ls.moy      = lp.mask_oy;
                ws.scene->layers.push_back(ls);

                if (nch > 0) {
                    std::vector<BoostSharedPtr> sub_ch;
                    if (!copy_children_seh(lp.ch_beg, nch, sub_ch)) return false;
                    const int next_scope = pushes_scope ? (scope_depth + 1) : scope_depth;
                    if (!walk_sibling_list(sub_ch, kf_res.child_ctx, depth + 1, next_scope, ws, /*in_inactive_cel=*/false)) return false;
                }
                ws.scene->layers[fidx].subtree_end = static_cast<uint32_t>(ws.scene->layers.size());
                continue;
            }

            if (facts.is_correction) {
                // PR 2A: tonal correction -> NodeKind::AdjustLut. Its LUT is baked / rechecked on the UI thread
                // after the walk (resolve_adjust_luts); the layer's own [+0xB8] target is never read.
                facts.stage               = gp::PlanStage::Final;
                facts.leaf_fx_unsupported = (lp.cb50 != nullptr)
                    ? !(layer_fx_cb50_ && lp.cb50 == layer_fx_cb50_ && !lp.is_fx_prop)
                    : lp.is_fx_prop;
                facts.has_world_xform  = !node_xf.is_identity();
                facts.has_mask_surface = m0_sid.valid() || m1_sid.valid();
                {
                    gp::ColorizeInputs ci = lp.cz;
                    ci.rbpp     = 4u;
                    ci.has_mask = facts.has_mask_surface;
                    gp::ColorizeSpec cz{};
                    facts.colorize_verdict = gp::resolve_colorize(ci, cz);
                }
                plan = gp::plan_layer(facts, policy_);
                if (plan.rejected()) { apply_plan(plan, 7u, false, false, facts.has_world_xform); return false; }
                gp::LayerState ls{};
                ls.layer_id   = reinterpret_cast<uint64_t>(layer);
                ls.layer_ctrl = layer_ctrl;
                ls.kind       = gp::NodeKind::AdjustLut;
                ls.blend      = static_cast<uint8_t>(lp.blend_mode);
                ls.opacity    = eff_op;
                ls.flags      = cflag;
                ls.mask[0]    = m0_sid;
                ls.mask[1]    = m1_sid;
                ls.mox        = lp.mask_ox;
                ls.moy        = lp.mask_oy;
                ws.scene->layers.push_back(ls);
                ++ws.scene->adjust_count;
                continue;
            }

            // Leaf raster layer
            // PR 1C: Vector/Text/3D layers carry their own non-null PropID 0x50 renderer callback
            // (not LayerEffect::Cb50), which EnsureRendered already runs into [layer+0xB8]; only
            // reject them on an active PropID 0x012C layer effect.
            const bool is_special_lazy = is_lazy && (lp.is_vector || lp.is_text || lp.is_3d);
            facts.stage               = gp::PlanStage::Leaf;
            facts.leaf_fx_unsupported = is_special_lazy
                ? lp.is_fx_prop
                : ((lp.cb50 != nullptr)
                    ? !(layer_fx_cb50_ && lp.cb50 == layer_fx_cb50_ && !lp.is_fx_prop)
                    : lp.is_fx_prop);
            // PR 3B (Gate G5B): an active PropID 0x12C effect leaf may lower through the ProxyFx rung.
            gp::FxInfoParams fx_prm{};
            uint64_t fx_key = 0ULL;
            if (facts.leaf_fx_unsupported) {
                const bool anim = facts.has_keyframes || facts.fill_animated || !node_xf.is_identity();
                facts.fx_proxy = classify_proxy_fx(lp, is_lazy, mask_on && (lp.mask_c8 != nullptr || lp.mask_98 != nullptr),
                                                   cflag != 0u, anim, ws.renderer_flags, fx_prm, fx_key);
            }
            const bool fx_proxy = facts.leaf_fx_unsupported && facts.fx_proxy == gp::FxProxyVerdict::Proxy;
            const uint8_t* color_mip = is_lazy ? lp.cache_mipmap : lp.mipmap;
            facts.has_color_mipmap    = (color_mip != nullptr);
            gp::SurfaceId c_sid{ 0u };
            gp::CanonDecision canon_dec{}; // E82 canonical 3D: reject == kCanonOk -> canonical layer (Section 3.8)
            uint32_t color_bad_fmt = 0u;
            if ((!facts.leaf_fx_unsupported || fx_proxy) && facts.has_color_mipmap) {
                bool fmt_bad = false;
                if (is_lazy) {
                    LazyReg lr{ reinterpret_cast<uintptr_t>(layer), layer_ctrl, lp.cache_ox, lp.cache_oy, lazy_flags };
                    // E82 pose cache (Section 4.1): animated 3D CspLazy color caches only (static 3D keeps the
                    // clean-bit path; vector / text / fill / masks are never pose-keyed in this version).
                    gp::PoseKeyInputs pin{};
                    const bool pose_elig = pose_ctx_.enabled && lp.is_3d && kf_res.lazy_always_ensure && !ws.census_all_cels && !fx_proxy;
                    if (pose_elig) {
                        pin.enabled          = true;
                        pin.is_3d            = true;
                        pin.always_ensure    = true;
                        pin.is_mask          = false;
                        pin.census           = ws.census_all_cels;
                        pin.bypass_live_edit = pose_ctx_.bypass_live_edit;
                        (void)pose3d::inspect_layer_kf_seh(pose_pf_, const_cast<void*>(static_cast<const void*>(layer)),
                                                           pin.own_840, pin.anc_or_83f, pin.xf_hash);
                        pin.frame_bits    = pose_ctx_.frame_bits;
                        pin.frame_valid   = (pose_ctx_.frame_bits != Timeline3DState::kNoFrame);
                        pin.doc_id        = ws.scene->doc_id;
                        pin.canvas_w      = ws.scene->canvas_w;
                        pin.canvas_h      = ws.scene->canvas_h;
                        pin.layer_ptr     = reinterpret_cast<uintptr_t>(layer);
                        pin.layer_ctrl    = layer_ctrl;
                        pin.chain_ctrl    = lp.chain_ctrl;
                        pin.cache_ox      = lp.cache_ox;
                        pin.cache_oy      = lp.cache_oy;
                        for (int k = 0; k < 4; ++k) pin.off[k] = lp.off[k];
                        pin.edit_epoch_3d = pose_ctx_.edit_epoch_3d;
                        pin.pose_salt     = pose_ctx_.pose_salt;
                        lr.pose_in        = &pin;
                    }
                    // E82 canonical 3D (canonical design Section 3.1): a candidate registers its real cache without a
                    // pose key; decide_canon() then decides on the Level-0 facts. A rejection re-registers it pose-keyed
                    // (today's path, unchanged).
                    const bool canon_try = pose_elig && pose_ctx_.canon_enabled && !pose_ctx_.bypass_live_edit &&
                                           kf_res.clear_lazy_node_xf && kf_res.baked_xf_valid && lp.prop_840 == 0 && !lazy_mask;
                    uint64_t canon_shape = 0ULL;
                    if (canon_try) {
                        canon_shape = pose3d::read_layer_0834_shape_seh(pose_pf_, const_cast<void*>(static_cast<const void*>(layer)));
                        lr.pose_in = nullptr;
                    }
                    facts.color_registered = register_surface_seh(color_mip, true, false, *ws.surfaces, c_sid, fmt_bad, false, nullptr, &lr, &color_bad_fmt);
                    if (canon_try && facts.color_registered) {
                        gp::SurfaceDesc* real = ws.surfaces->get_mut(c_sid);
                        gp::CanonInputs cin{};
                        cin.enabled       = true;
                        cin.pose_eligible = true;
                        cin.own_840       = (lp.prop_840 != 0);
                        cin.lazy_mask     = lazy_mask;
                        bool latched = false, honored = false;
                        if (pose_ctx_.canon_state && real) pose_ctx_.canon_state(pose_ctx_.canon_ctx, real->stable_key, latched, honored);
                        cin.latched       = latched;
                        cin.baked_valid   = kf_res.baked_xf_valid;
                        cin.baked         = kf_res.baked_xf;
                        cin.shape_hash    = canon_shape;
                        cin.cache_ox      = lp.cache_ox;
                        cin.cache_oy      = lp.cache_oy;
                        cin.canvas_w      = ws.scene->canvas_w;
                        cin.canvas_h      = ws.scene->canvas_h;
                        cin.lod_k         = pose_ctx_.lod_k;
                        cin.num_levels    = real ? real->num_levels : 0u;
                        cin.snap          = pose_ctx_.snap_allowed && honored;
                        cin.phase_div     = pose_ctx_.phase_div;
                        cin.base          = pin;
                        cin.base.cache_mipmap = reinterpret_cast<uintptr_t>(color_mip);
                        cin.base.l0_w     = real ? real->levels[0].w : 0;
                        cin.base.l0_h     = real ? real->levels[0].h : 0;
                        cin.base.format_sig = real ? real->levels[0].format_sig : 0u;
                        canon_dec = gp::decide_canon(cin);
                        if (canon_dec.reject == gp::kCanonOk && real) {
                            real->lazy_flags = static_cast<uint8_t>(real->lazy_flags | gp::kLazyCanonSrc);
                        } else {
                            pose_stats_.canon_rej_mask |= (1u << std::min<uint32_t>(canon_dec.reject, 31u));
                            canon_dec.reject = (canon_dec.reject == gp::kCanonOk) ? gp::kCanonRejDisabled : canon_dec.reject;
                            lr.pose_in = &pin; // today's pose-keyed path
                            facts.color_registered = register_surface_seh(color_mip, true, false, *ws.surfaces, c_sid, fmt_bad, false, nullptr, &lr, &color_bad_fmt);
                        }
                    } else if (canon_try) {
                        canon_dec.reject = gp::kCanonRejDisabled;
                    }
                } else {
                    facts.color_registered = register_surface_seh(color_mip, true, false, *ws.surfaces, c_sid, fmt_bad, ws.allow_surf_cache, ws.surf_cache_hits, nullptr, &color_bad_fmt);
                }
                facts.color_format_bad = !facts.color_registered && fmt_bad;
            }
            plan = gp::plan_layer(facts, policy_);
            if (plan.rejected()) { apply_plan(plan, 6u, is_lazy, lazy_mask, false, color_bad_fmt, 0u); return false; }
            if (plan.skipped()) { ++last_leaf_skips_; drop_layer(); continue; }
            const bool is_proxy = (plan.origin == gp::SurfaceOrigin::ProxyFx);

            // PR 3B: canvas-aligned ProxyFx surface over the layer's own (eager) color surface.
            gp::SurfaceId fx_sid{ 0u };
            if (is_proxy) {
                const gp::SurfaceDesc* src_sd = ws.surfaces->get(c_sid);
                if (!src_sd || lp.mipmap == nullptr || lp.chain_ctrl == 0u || layer_ctrl == 0u) {
                    gp::LayerPlan r{};
                    r.action = gp::PlanAction::Reject;
                    r.feature = gp::FeatureId::LeafLayerFx;
                    r.inelig = gp::kIneligUnmatSpecial;
                    apply_plan(r, 6u, false, false, false, 0u, 0u);
                    return false;
                }
                const gp::SurfaceDesc fxd = gp::make_proxy_fx_surface(*src_sd, c_sid, reinterpret_cast<uintptr_t>(layer), layer_ctrl,
                                                                      lp.layer_ox, lp.layer_oy, fx_key, fx_prm,
                                                                      ws.scene->canvas_w, ws.scene->canvas_h);
                fx_sid = ws.surfaces->upsert(fxd);
            }

            gp::LayerState ls{};
            ls.layer_id = reinterpret_cast<uint64_t>(layer);
            ls.kind     = gp::NodeKind::Raster;
            ls.blend    = static_cast<uint8_t>(lp.blend_mode);
            ls.opacity  = eff_op;
            ls.flags    = cflag;
            ls.color    = is_proxy ? fx_sid : c_sid;
            ls.mask[0]  = m0_sid;
            ls.mask[1]  = m1_sid;
            ls.ox       = is_proxy ? 0 : (is_lazy ? lp.cache_ox : (kf_res.use_kf_ox ? kf_res.kf_ox : lp.layer_ox));
            ls.oy       = is_proxy ? 0 : (is_lazy ? lp.cache_oy : (kf_res.use_kf_ox ? kf_res.kf_oy : lp.layer_oy));
            ls.mox      = lazy_mask ? lazy_mox : lp.mask_ox;
            ls.moy      = lazy_mask ? lazy_moy : lp.mask_oy;
            facts.stage            = gp::PlanStage::Final;
            facts.has_world_xform  = !node_xf.is_identity();
            facts.has_world_homography = kf_res.has_node_h && !is_lazy; // PR 4
            facts.has_mask_surface = m0_sid.valid() || m1_sid.valid();
            facts.lazy_feature     = lazy_feat;
            uint32_t cz_pack = 0u;
            if (is_proxy) {
                // CSP's CompositeLayerFx bakes the effect + Layer Color: no Colorize op, plan Final directly.
                facts.colorize_tone = lp.cz.tone_on;
                plan = gp::plan_layer(facts, policy_);
                if (plan.rejected()) { apply_plan(plan, 7u, false, false, facts.has_world_xform, 0u, 0u); return false; }
                ws.scene->rung_mask |= (1u << static_cast<uint32_t>(plan.rung));
                gp::ProxyFxLayerRef pr{};
                pr.layer_ptr  = reinterpret_cast<uintptr_t>(layer);
                pr.layer_ctrl = layer_ctrl;
                pr.chain_ptr  = reinterpret_cast<uintptr_t>(lp.mipmap);
                pr.chain_ctrl = lp.chain_ctrl;
                pr.fx         = fx_sid;
                pr.src        = c_sid;
                pr.fx_key     = fx_key;
                ws.scene->proxy_fx.push_back(pr);
                ws.scene->layers.push_back(ls);
                continue;
            }
            {
                // PR 1D / 1E / 1F / Issue #109: resolve CSP's PWBlockRender layer-color / tone setup (Gate G3).
                gp::ColorizeInputs ci = lp.cz;
                const gp::SurfaceDesc* csd = ws.surfaces->get(c_sid);
                ci.rbpp       = csd ? (csd->levels[0].format_sig & 0xFFu) : 4u;
                ci.has_mask   = facts.has_mask_surface;
                ci.multi_mask = m0_sid.valid() && m1_sid.valid();
                gp::ColorizeSpec cz{};
                gp::ColorizeVerdict v = gp::resolve_colorize(ci, cz);
                cz_pack = pack_cz_diag(ci, v, is_lazy);
                if (is_lazy && v != gp::ColorizeVerdict::Plain) {
                    // CSP-rendered lazy caches are not colorized by us (unverified) -> Stock.
                    gp::LayerPlan r{};
                    r.action = gp::PlanAction::Reject;
                    r.inelig = gp::kIneligLayerFx5DE;
                    apply_plan(r, 7u, is_lazy, lazy_mask, facts.has_world_xform, 0u, cz_pack);
                    return false;
                }
                facts.colorize_verdict = v;
                facts.colorize_tone    = ci.tone_on;
                facts.colorize_tint    = ci.layer_color_on ||
                                         (ci.has_5dd && ci.expr != 0 && ci.expr_black == 0 && ci.expr_white != 0);
                facts.colorize_mono    = (ci.rbpp == 0u); // PR 1E: alpha-only source (kill bit 12)
                if (v == gp::ColorizeVerdict::Lowered) ls.colorize = cz;
            }
            plan = gp::plan_layer(facts, policy_);
            if (plan.rejected()) { apply_plan(plan, 7u, is_lazy, lazy_mask, facts.has_world_xform, 0u, cz_pack); return false; }
            ws.scene->rung_mask |= (1u << static_cast<uint32_t>(plan.rung));
            if (is_lazy) {
                gp::LazyLayerRef lz{};
                lz.layer_ptr  = reinterpret_cast<uintptr_t>(layer);
                lz.layer_ctrl = layer_ctrl;
                lz.color      = c_sid;
                lz.mask       = lazy_mask ? m0_sid : gp::SurfaceId{ 0u };
                lz.feature    = lazy_feat;
                const gp::SurfaceDesc* csd = ws.surfaces->get(c_sid);
                lz.flags      = csd ? csd->lazy_flags : lazy_flags;
                if (lazy_feat == gp::FeatureId::LazyFillLayer) {
                    lz.fill_key = gp::fill_content_key(lp.fill_kind, reinterpret_cast<uintptr_t>(layer), lp.fill_type,
                                                       lp.flags160, lp.fill_holder, lp.fill_payload0);
                }
                ws.scene->lazy.push_back(lz);
            }
            if (is_lazy && canon_dec.reject == gp::kCanonOk && canon_dec.space_key != 0ULL) {
                // E82 canonical 3D (Section 3.8): the layer reads its virtual canonical surface through a pure translation
                // (Path B for an integer U, Path A / Keys for U = t). plan_layer facts are untouched (rewrite after Final).
                const gp::SurfaceDesc* real = ws.surfaces->get(c_sid);
                if (real && real->num_levels > pose_ctx_.lod_k) {
                    const uint8_t k = pose_ctx_.lod_k;
                    gp::CanonLayerRef cr{};
                    cr.layer_ptr    = reinterpret_cast<uintptr_t>(layer);
                    cr.layer_ctrl   = layer_ctrl;
                    cr.real         = c_sid;
                    cr.real_key     = real->stable_key;
                    cr.space_key    = canon_dec.space_key;
                    cr.family_key   = canon_dec.family_key;
                    cr.split        = canon_dec.split;
                    cr.lod_k        = k;
                    cr.phase_locked = canon_dec.phase_locked;
                    cr.subpixel_disp = pose_ctx_.subpixel && canon_dec.phase_locked && !canon_dec.split.exact();
                    cr.tx           = canon_dec.tx;
                    cr.ty           = canon_dec.ty;
                    cr.cache_ox     = lp.cache_ox;
                    cr.cache_oy     = lp.cache_oy;
                    const gp::SurfaceLevelInfo& lk = real->levels[k];
                    cr.cache_w_lod  = (lk.valid && lk.w > 0) ? lk.w : std::max<int32_t>(1, (real->levels[0].w + (1 << k) - 1) >> k);
                    cr.cache_h_lod  = (lk.valid && lk.h > 0) ? lk.h : std::max<int32_t>(1, (real->levels[0].h + (1 << k) - 1) >> k);
                    const gp::SurfaceDesc cd = gp::make_canon_surface(*real, canon_dec.space_key, canon_dec.split, k, lp.cache_ox, lp.cache_oy);
                    cr.canon        = ws.surfaces->upsert(cd);
                    ls.color        = cr.canon;
                    ls.ox           = -gp::kCanonBias0;
                    ls.oy           = -gp::kCanonBias0;
                    ls.flags        = static_cast<uint8_t>(ls.flags | gp::kNodeHasAffine);
                    ls.affine_idx   = static_cast<uint32_t>(ws.scene->affines.size());
                    ws.scene->affines.push_back(gp::canon_display_affine(cr));
                    ws.scene->canon.push_back(cr);
                    ++pose_stats_.canon;
                    pose_stats_.canon_tx = cr.tx; pose_stats_.canon_ty = cr.ty;
                    pose_stats_.canon_dx = cr.split.dx; pose_stats_.canon_dy = cr.split.dy;
                    pose_stats_.canon_rx = cr.split.rx; pose_stats_.canon_ry = cr.split.ry;
                    pose_stats_.canon_cox = cr.cache_ox; pose_stats_.canon_coy = cr.cache_oy;
                    ws.scene->layers.push_back(ls);
                    continue;
                }
            }
            if (kf_res.has_node_h && !is_lazy && plan.xform == gp::XformKind::Homography) {
                // PR 4: projective keyframe -> ResampleCS projective jobs (FrameScene::homographies).
                ls.flags      = static_cast<uint8_t>(ls.flags | gp::kNodeHasHomography | (lp.kf_h_nearest ? gp::kNodeResampleNearest : 0u));
                ls.homog_idx  = static_cast<uint32_t>(ws.scene->homographies.size());
                ws.scene->homographies.push_back(kf_res.node_h);
            } else if (facts.has_world_xform) {
                ls.flags     |= gp::kNodeHasAffine;
                ls.affine_idx = static_cast<uint32_t>(ws.scene->affines.size());
                ws.scene->affines.push_back(node_xf);
            }
            ws.scene->layers.push_back(ls);
        }
        return true;
    }

    static bool read_ptr_at_seh(const uint8_t* addr, const uint8_t*& out_ptr) noexcept {
        out_ptr = nullptr;
        __try {
            out_ptr = *reinterpret_cast<const uint8_t* const*>(addr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    gp::FeaturePolicy policy_ = gp::FeaturePolicy::current_default();
    bool           mask_materializer_ok_ = false;
    Void1Fn        fn_sp_dtor_        = nullptr;
    Int1Fn         fn_is_passthrough_ = nullptr;
    Int2Fn         fn_has_flag_       = nullptr;
    GetPropIntFn   fn_get_prop_int_   = nullptr;
    GetPropPtrFn   fn_get_prop_ptr_   = nullptr;
    GetPropPtrFn   fn_get_prop_cb20_  = nullptr;
    GetPropSpFn    fn_get_prop_sp_    = nullptr;
    HasPropFn      fn_has_prop_       = nullptr;
    GetPropColorFn fn_get_prop_color_ = nullptr;
    Int1Fn         fn_get_def_alpha_  = nullptr;
    GetMipLevelFn  fn_get_mip_lvl_    = nullptr;
    ComputeViewFn  fn_comp_vr_        = nullptr;
    ViewToCliFn    fn_v2c_rc_         = nullptr;
    const void*    paper_cb20_        = nullptr;
    const void*    layer_fx_cb50_     = nullptr;
    const void*    correction_cb20_   = nullptr; // PR 2A: Correction::Cb20 (0x1424B6580, PropID 0x21 kind 0x0D)
    uintptr_t      fx_info_vtbl_      = 0u;      // PR 3B: PWLayerEffectInfo vtable (0x144D2A858) for the 0x12C type check
    mutable gp::FxProxyReject last_fx_reject_ = gp::FxProxyReject::None;
    mutable uint32_t       last_leaf_skips_   = 0u;
    GetPropIntFn   fn_get_layer_prop_int_ = nullptr; // PR 2A: PWLayer::GetPropInt (0x1423BF300)
    PwStrDataFn    fn_pwstr_data_     = nullptr; // PR 2B: PWString::GetData (0x1421823D0)
    bool           proof_disp_check_  = false;   // PR 2B (Gate G5 C2)
    uintptr_t      exe_base_          = 0u;
    mutable std::unordered_map<SurfaceCacheKey, gp::SurfaceDesc, SurfaceCacheKeyHash> surface_cache_;
    mutable uint64_t surface_cache_seq_         = 0ULL;
    mutable uint64_t surface_cache_content_gen_ = 0ULL;
    mutable std::vector<uint64_t> occ_scratch_; // Level-0 occupancy bits (UI thread only: build_scene)
    // E82 pose cache (UI thread only).
    PoseCtx                pose_ctx_{};
    pose3d::PropFns        pose_pf_{};
    mutable PoseBuildStats pose_stats_{};
};

// ============================================================================
// Engine 82 Public Facade for dllmain.cpp
// ============================================================================

class GpuPlaybackController {
public:
    enum class PaintVerdict : uint8_t {
        FallbackStock  = 0,
        BypassCpuPaint = 1,
        SkipSecondary  = 2
    };

    enum class InteractiveMode : uint8_t {
        None      = 0,
        Playback  = 1,
        Scrub     = 2,
        PanZoom   = 3,
        LiveBrush = 4,
    };

    struct PlayStartGuard {
        int32_t* field_ptr   = nullptr;
        int32_t  saved_value = 0;
        bool     suppressed  = false;

        ~PlayStartGuard() noexcept { restore(); }
        PlayStartGuard() noexcept = default;
        PlayStartGuard(const PlayStartGuard&) = delete;
        PlayStartGuard& operator=(const PlayStartGuard&) = delete;
        PlayStartGuard(PlayStartGuard&& o) noexcept
            : field_ptr(o.field_ptr), saved_value(o.saved_value), suppressed(o.suppressed) {
            o.field_ptr = nullptr; o.suppressed = false;
        }
        void restore() noexcept {
            if (suppressed && field_ptr) {
                write_i32_seh(field_ptr, saved_value);
                suppressed = false;
                field_ptr  = nullptr;
            }
        }
    private:
        static void write_i32_seh(int32_t* p, int32_t v) noexcept {
            __try { *p = v; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    };

    GpuPlaybackTelemetry stats{};

    GpuPlaybackController() noexcept = default;
    GpuPlaybackController(const GpuPlaybackController&) = delete;
    GpuPlaybackController& operator=(const GpuPlaybackController&) = delete;
    ~GpuPlaybackController() noexcept {
        if (preplan_state_) {
            preplan_state_->alive.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(preplan_state_->mtx);
                preplan_state_->stop = true;
            }
            preplan_state_->cv.notify_all();
        }
        if (preplan_thread_.joinable()) {
            if (gp::g_vram_process_detaching.load(std::memory_order_acquire)) {
                // Process is exiting under the loader lock: worker only sees heap-owned preplan_state_
                // with alive=false, so detaching never causes UAF or WaitForSingleObject deadlock.
                preplan_thread_.detach();
            } else {
                stop_preplan_worker();
            }
        }
    }

    void stop_preplan_worker_for_exit() noexcept {
        stop_preplan_worker();
    }

    void init(GpuTileEpochTable* epoch_tbl) noexcept {
        epoch_tbl_ = epoch_tbl;
        scene_reader_.init();
        tile_src_.bind(
            g_sym_table.helper_fn<CspTileDataSource::TeLockReadFn>("TileEntry::LockRead"),
            g_sym_table.helper_fn<CspTileDataSource::TeUnlockReadFn>("TileEntry::UnlockRead"),
            epoch_tbl_
        );
        tile_src_.bind_pose_probe(&GpuPlaybackController::pose_probe_thunk, this); // E82 pose cache
        sandbox_.bind(
            g_sym_table.helper_fn<gp::EnsureRenderedFn>("PWLayer::EnsureRendered"),
            g_sym_table.helper_fn<gp::EnsureMaskFn>("PWLayer::EnsureMask"),
            mat_hooks_, sandbox_log_
        );
        // PR 2A (Gate G4): CSP correction-kernel probe bindings (missing symbol -> can_probe() false -> Stock).
        gp::CorrectionProbeFns pf{};
        pf.get_corr_sp   = g_sym_table.helper_fn<gp::CorrectionProbeFns::GetCorrSpFn>("PWLayer::GetPropCorrection");
        pf.corr_render   = g_sym_table.helper_fn<gp::CorrectionProbeFns::CorrRenderFn>("Correction::RenderTarget");
        pf.off_create    = g_sym_table.helper_fn<gp::CorrectionProbeFns::OffCreateFn>("PWOffscreen::Create");
        pf.off_init_rgba = g_sym_table.helper_fn<gp::CorrectionProbeFns::OffInitRgbaFn>("PWOffscreen::InitRgba");
        pf.acc_ctor      = g_sym_table.helper_fn<gp::CorrectionProbeFns::AccCtorFn>("TileAcc::Ctor");
        pf.acc_lock      = g_sym_table.helper_fn<gp::CorrectionProbeFns::AccLockFn>("TileAcc::LockRect");
        pf.acc_seek      = g_sym_table.helper_fn<gp::CorrectionProbeFns::AccSeekFn>("TileAcc::Seek");
        pf.acc_dtor      = g_sym_table.helper_fn<gp::CorrectionProbeFns::Void1Fn>("TileAcc::Dtor");
        pf.sp_dtor       = g_sym_table.helper_fn<gp::CorrectionProbeFns::Void1Fn>("SharedPtr::Dtor");
        sandbox_.bind_probe(pf);
        // PR 2B (Gate G5 §1): CSP's own color-proof converter (missing symbol -> can_proof() false -> Stock).
        gp::ProofProbeFns qf{};
        qf.is_ready = g_sym_table.helper_fn<gp::ProofProbeFns::IsReadyFn>("PWColorTranslation::IsReady");
        qf.convert  = g_sym_table.helper_fn<gp::ProofProbeFns::ConvertFn>("PWColorTranslation::Convert");
        qf.sp_dtor  = g_sym_table.helper_fn<gp::ProofProbeFns::Void1Fn>("SharedPtr::Dtor");
        sandbox_.bind_proof(qf);
        // PR 3A (Gate G5 C5): PWOffscreen tile-storage release for future ProxyCb20 / ProxyFx scratch cleanup.
        gp::TileReleaseFns tf{};
        tf.release_tile      = g_sym_table.helper_fn<gp::TileReleaseFns::ReleaseTileFn>("PWOffscreen::ReleaseTile");
        tf.release_all_tiles = g_sym_table.helper_fn<gp::TileReleaseFns::ReleaseAllTilesFn>("PWOffscreen::ReleaseAllTiles");
        tf.get_tile_idx      = g_sym_table.helper_fn<gp::TileReleaseFns::GetTileIdxFn>("PWOffscreen::GetTileIdx");
        tf.is_tile_allocated = g_sym_table.helper_fn<gp::TileReleaseFns::IsTileAllocFn>("PWOffscreen::IsTileAllocated");
        sandbox_.bind_tile_release(tf);
        // PR 3B (Gate G5B): CompositeLayerFx + PWBlockRender for the ProxyFx transient-scratch renders, cb52 halo check.
        gp::FxRenderFns xf{};
        xf.clfx    = g_sym_table.helper_fn<gp::FxRenderFns::CompositeLayerFxFn>("LayerEffect::CompositeLayerFx");
        xf.cb52    = g_sym_table.helper_fn<gp::FxRenderFns::Cb52Fn>("LayerEffect::Cb52");
        xf.br_ctor = g_sym_table.helper_fn<gp::FxRenderFns::BrCtorFn>("PWBlockRender::Ctor");
        xf.br_dtor = g_sym_table.helper_fn<gp::FxRenderFns::Void1Fn>("PWBlockRender::Dtor");
        sandbox_.bind_fx(xf);
        // E82 canonical 3D (Section 3.4): TileEntry::Invalidate (missing symbol -> can_invalidate() false -> no phase lock).
        sandbox_.bind_tile_invalidate(g_sym_table.helper_fn<gp::sandbox_detail::TileInvalidateFn>("TileEntry::Invalidate"));
    }

    // PR 1C wiring from dllmain.cpp (call before init()): ScopedCspMaterializeOp enter/leave (I-MAT-CTX)
    // and the log sink for I-SEH-LATCH trips.
    using WindowInvalidateFn = void (*)(HWND, const RECT*) noexcept;
    void set_window_invalidate_fn(WindowInvalidateFn fn) noexcept {
        window_invalidate_fn_ = fn;
    }

    void set_materialize_ctx_hooks(gp::MatCtxHooks hooks, gp::CspSandbox::LogFn log) noexcept {
        mat_hooks_   = hooks;
        sandbox_log_ = log;
    }

    // UI thread, root CompositeLayerStackIntoOffscreen entry: its `renderer` arg is EnsureMask's first
    // argument (verified 0x1425AC597 -> 0x1425ACB9A -> 0x1425AF99A -> 0x1425B17FC). Keep a small ring
    // set of observed renderer pointers so Navigator / Sub View / other tabs never clobber the main view.
    void note_composite_renderer(void* renderer) noexcept {
        if (!renderer) return;
        for (uint32_t i = 0u; i < kMaxCompositeRenderers; ++i) {
            if (composite_renderers_[i].load(std::memory_order_acquire) == renderer) return;
        }
        const uint32_t slot = composite_renderer_next_.fetch_add(1u, std::memory_order_relaxed) % kMaxCompositeRenderers;
        composite_renderers_[slot].store(renderer, std::memory_order_release);
    }

    bool has_composite_renderer(void* renderer) const noexcept {
        if (!renderer) return false;
        for (uint32_t i = 0u; i < kMaxCompositeRenderers; ++i) {
            if (composite_renderers_[i].load(std::memory_order_acquire) == renderer) return true;
        }
        return false;
    }

    void configure(
        bool                enabled,
        int32_t             vram_mb,
        uint32_t            first_frame_ms,
        D3D11FlipPresenter& presenter,
        uint32_t            feature_mask = 0xFFFFFFFFu,
        uint32_t            lut_vram_mb  = gp::kDefaultLutMb,
        uint32_t            mat_budget_ms = 2u,
        int32_t             memo_share_pct = static_cast<int32_t>(gp::PagePool::kDefaultMemoSharePct)
    ) noexcept {
        vram_mb_cfg_        = vram_mb;
        memo_share_pct_cfg_ = gp::PagePool::clamp_memo_share_pct(static_cast<uint32_t>(std::max<int32_t>(0, memo_share_pct)));
        first_frame_ms_cfg_ = std::clamp<uint32_t>(first_frame_ms, 40u, 1000u);
        lut_vram_mb_cfg_    = std::clamp<uint32_t>(lut_vram_mb, 8u, 256u);
        mat_budget_ms_cfg_  = std::min<uint32_t>(mat_budget_ms, 16u);
        feature_mask_cfg_   = feature_mask;
        const gp::FeaturePolicy pol = gp::FeaturePolicy::current_default(feature_mask, gp::CspSandbox::tripped());
        if (pol.policy_hash() != scene_reader_.policy().policy_hash()) {
            // A kill-switch change re-lowers every layer: no reuse of frames/pre-plans built under the old policy.
            wait_and_cancel_preplan();
            scene_reader_.set_policy(pol);
            invalidate_same_frame_reuse();
            engine_.invalidate_frame_cache();
        }
        const bool was = enabled_.exchange(enabled, std::memory_order_acq_rel);
        if (enabled && !was) {
            if (epoch_tbl_) epoch_tbl_->add_extra_user();
        } else if (!enabled && was) {
            if (epoch_tbl_) epoch_tbl_->remove_extra_user();
            paint_cpu_behind_overlay(presenter);
            release_all(presenter, true);
        }
    }

    // Turning the GPU off mid-gesture: CSP's own window buffer still holds the picture from before the gesture. Let it
    // paint the current one behind the overlay first, so removing the overlay never uncovers an old frame.
    // UI thread, outside WM_PAINT. No-op without an overlay.
    void paint_cpu_behind_overlay(D3D11FlipPresenter& presenter) noexcept {
        if (in_timeout_redraw_ || presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) return;
        HWND h = presenter.active_hwnd();
        const D3D11FlipRect sc = active_settle_scope(presenter);
        if (!h || !IsWindow(h) || sc.empty()) return;
        wait_and_cancel_preplan();
        canon_settle();
        ScopedTlsBool redraw_guard(in_timeout_redraw_, true);
        const RECT r{ sc.x0, sc.y0, sc.x1, sc.y1 };
        // CSP can answer a repaint without redrawing the canvas (an empty dirty list, a paint already queued): check that
        // it really painted and copied the whole overlay area, and ask once more if not.
        for (int attempt = 0; attempt < 2; ++attempt) {
            timeout_redraw_saw_paint_ = false;
            timeout_redraw_saw_blit_  = false;
            invalidate_canvas_window(h, sc);
            ::RedrawWindow(h, &r, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            if (timeout_redraw_saw_paint_ && timeout_redraw_saw_blit_) break;
            stats.diag_settle_to_no_paint.fetch_add(1ULL, std::memory_order_relaxed);
        }
        ::GdiFlush();
        dwm_flush_safe();
        if (D3D11FlipPresenter::is_non_primary_monitor_hwnd(h)) (void)presenter.wait_target_monitor_vblank(h);
        dwm_flush_safe();
    }

    // Complete-frame policy (gpu_playback_complete_frames).
    void set_complete_frames(bool on) noexcept { complete_frames_cfg_ = on; }

    // Blit side: this paint skipped the CPU for a GPU frame that could not be shown. The window buffer is therefore
    // out of date. Leave GPU mode so the repaint the caller just queued is a CPU paint; without this the next paint
    // skips the CPU again and the canvas stays frozen for the rest of the gesture.
    // A single failure on the window's side (just resized, minimized) costs this frame only; a second one in a row, or
    // one on the GPU's side, leaves the document to the CPU for a while.
    void note_lease_present_failed(D3D11FlipPresenter& presenter, bool gpu_side) noexcept {
        stats.gp_present_fails.fetch_add(1, std::memory_order_relaxed);
        note_streak_doc(session_.doc_id);
        const bool pause = gpu_side || (++present_fail_streak_ >= 2u);
        const uint64_t doc = session_.doc_id;
        if (const HWND h = presenter.active_hwnd(); h && (!IsWindow(h) || IsIconic(h))) {
            // No paint will come that could take the overlay down behind the scenes, and nobody sees it go.
            presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
        }
        if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease) {
            fallback_to_stock(doc, presenter, /*latch_for_doc=*/false);
        } else {
            wait_and_cancel_preplan();
            invalidate_same_frame_reuse();
            canon_settle();
            gp::SessionEffects eff{};
            session_ = gp::reduce_session(session_, gp::SessionEvent::DisableOrStockMode, eff);
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            interactive_mode_.store(0u, std::memory_order_relaxed);
        }
        if (pause) latch_fallback(doc, /*hitched=*/true);
    }

    // Blit side: the frame is on the screen.
    void note_lease_presented() noexcept {
        present_fail_streak_ = 0u;
        fallback_retry_ms_   = kFallbackRetryMs; // the next trouble starts with a short pause again
    }

    // E82 pose-keyed 3D cache settings (any thread). Applied on the UI thread at the next paint / pre-plan kick
    // (after the pre-plan worker is quiet): turning it off purges every pose page and bumps the pose salt.
    void configure_pose3d(bool enabled, int32_t vram_pct, int32_t max_poses, int32_t audit_every,
                          bool canon3d = true, bool canon_subpixel = true, bool canon_snap = true, int32_t canon_phase_div = 4,
                          int32_t canon_audit_every = 1, int32_t canon_audit_lsb = 2, int32_t idle_pressure_ms = 20000) noexcept {
        pose_vram_pct_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(vram_pct, 10, 90)), std::memory_order_relaxed);
        pose_max_poses_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(max_poses, 64, 16384)), std::memory_order_relaxed);
        pose_audit_every_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(audit_every, 0, 100000)), std::memory_order_relaxed);
        // E82 canonical 3D + idle pressure (canonical design Section 6).
        canon_subpixel_cfg_.store(canon_subpixel, std::memory_order_relaxed);
        canon_snap_cfg_.store(canon_snap, std::memory_order_relaxed);
        canon_phase_div_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(canon_phase_div, 1, 8)), std::memory_order_relaxed);
        canon_audit_every_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(canon_audit_every, 0, 1000)), std::memory_order_relaxed);
        canon_audit_lsb_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(canon_audit_lsb, 0, 16)), std::memory_order_relaxed);
        idle_pressure_ms_cfg_.store(static_cast<uint32_t>(std::clamp<int32_t>(idle_pressure_ms, 5000, 60000)), std::memory_order_relaxed);
        canon_enabled_cfg_.store(canon3d, std::memory_order_relaxed);
        pose_enabled_cfg_.store(enabled, std::memory_order_release);
    }
    bool     canon3d_configured() const noexcept { return canon_enabled_cfg_.load(std::memory_order_relaxed); }
    uint32_t idle_pressure_ms() const noexcept { return idle_pressure_ms_cfg_.load(std::memory_order_relaxed); }
    bool pose3d_configured() const noexcept { return pose_enabled_cfg_.load(std::memory_order_acquire); }

    bool is_enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

    bool is_playing_or_armed() const noexcept {
        return session_.phase == gp::SessionPhase::Armed || session_.phase == gp::SessionPhase::Playing;
    }

    bool has_pending_settle_detach() const noexcept {
        return pending_settle_detach_.load(std::memory_order_acquire);
    }

    bool is_fallback_settle_pending() const noexcept {
        return pending_settle_detach_.load(std::memory_order_acquire) && pending_settle_from_fallback_;
    }

    bool has_interactive_lease() const noexcept {
        if (pending_settle_detach_.load(std::memory_order_acquire) || settle_latch_.armed) return true;
        const uint32_t ph = stats.last_phase.load(std::memory_order_relaxed);
        if (ph == static_cast<uint32_t>(gp::SessionPhase::SettlePaint) ||
            ph == static_cast<uint32_t>(gp::SessionPhase::SettleBlit)) {
            return true;
        }
        const uint32_t m = interactive_mode_.load(std::memory_order_relaxed);
        return m >= static_cast<uint32_t>(InteractiveMode::Scrub) &&
               ph == static_cast<uint32_t>(gp::SessionPhase::Playing);
    }

    void set_settle_latch_timer_proc(TIMERPROC fn) noexcept { settle_latch_timer_proc_ = fn; }

    bool cancel_pending_settle_detach() noexcept {
        if (pending_settle_from_fallback_) return false;
        if (!pending_settle_detach_.load(std::memory_order_acquire)) return false;
        clear_pending_settle_latch(/*count_cancel=*/true);
        pending_settle_repaint_       = false;
        expected_settle_off_          = nullptr;
        stats.settle_keydown_defers.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void note_scrub_activity(uint64_t now_ms) noexcept {
        if (interactive_mode_.load(std::memory_order_relaxed) == static_cast<uint32_t>(InteractiveMode::Scrub)) {
            interactive_last_ms_.store(now_ms, std::memory_order_relaxed);
        }
    }

    // UI thread ONLY, strictly outside WM_PAINT (after EndPaint):
    //   Stage 1 (non-blocking): ::GdiFlush(), snapshot DWM cFrame, arm 2-frame SettleLatchGate + 16ms thread timer.
    //   Stage 2 (once DWM has latched the settled GDI bitmap across mixed-Hz monitors): park_playback_lease()
    //           so IDCompositionTarget + warm swapchain stay alive while the Canvas visual unmounts cleanly.
    // `force_sync=true` is used only when a brush stroke starts right on top of a pending settle.
    // Returns true if PlaybackLease was parked/detached (caller should bump g_blit_screen_epoch).
    bool flush_pending_settle_detach(
        D3D11FlipPresenter& presenter,
        uint64_t            now_ms = 0ULL,
        bool                force_sync = false
    ) noexcept {
        if (!pending_settle_detach_.load(std::memory_order_acquire)) return false;
        if (now_ms == 0ULL) now_ms = GetTickCount64();

        if (presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) {
            clear_pending_settle_latch(/*count_cancel=*/false);
            pending_settle_from_fallback_ = false;
            pending_settle_repaint_       = false;
            force_settle_reinv_sent_      = false;
            expected_settle_off_          = nullptr;
            gp::SessionEffects eff{};
            session_ = gp::reduce_session(session_, gp::SessionEvent::SettleBlitDone, eff);
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            canon_settle();
            clear_lazy_session_state();
            return false;
        }

        HWND settle_h = presenter.active_hwnd();
        uint64_t cframe = 0ULL;
        const bool has_cf = D3D11FlipPresenter::query_dwm_composition_frame(cframe);
        const bool non_pri = D3D11FlipPresenter::is_non_primary_monitor_hwnd(settle_h);

        if (!settle_latch_.armed) {
            ::GdiFlush();
            if (!force_sync) {
                const uint64_t period_ms = D3D11FlipPresenter::target_monitor_period_ms(settle_h);
                settle_latch_.arm(now_ms, has_cf, cframe, non_pri, period_ms);
                ensure_settle_latch_timer();
                return false;
            }
            dwm_flush_safe();
            if (non_pri) {
                if (presenter.wait_target_monitor_vblank(settle_h)) {
                    stats.settle_vblank_ok.fetch_add(1, std::memory_order_relaxed);
                } else {
                    stats.settle_vblank_fail.fetch_add(1, std::memory_order_relaxed);
                    dwm_flush_safe();
                }
                stats.settle_vblank_waits.fetch_add(1, std::memory_order_relaxed);
            }
            dwm_flush_safe();
        } else if (!force_sync) {
            if (!settle_latch_.ready(now_ms, has_cf, cframe)) return false;
        } else {
            bool sync_has_cf = has_cf;
            const bool latch_ready = complete_armed_settle_latch_sync(
                settle_latch_, now_ms, sync_has_cf, cframe, non_pri,
                [&]() noexcept { dwm_flush_safe(); },
                [&]() noexcept -> bool {
                    stats.settle_vblank_waits.fetch_add(1, std::memory_order_relaxed);
                    if (presenter.wait_target_monitor_vblank(settle_h)) {
                        stats.settle_vblank_ok.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                    stats.settle_vblank_fail.fetch_add(1, std::memory_order_relaxed);
                    return false;
                },
                [&](uint64_t& q_now, bool& q_has_cf, uint64_t& q_cframe) noexcept {
                    q_now = GetTickCount64();
                    q_has_cf = D3D11FlipPresenter::query_dwm_composition_frame(q_cframe);
                }
            );
            if (!latch_ready) {
                stats.diag_settle_sync_early.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }

        const bool from_fb = pending_settle_from_fallback_;
        const bool from_ceiling = pending_settle_from_ceiling_;
        const bool repaint = pending_settle_repaint_;
        const D3D11FlipRect post_inv = pending_post_detach_inv_;
        const D3D11FlipRect ceil_sc  = active_settle_scope(presenter);
        const uint64_t settle_dur_ms =
            (stop_stamp_ms_ > 0ULL && now_ms >= stop_stamp_ms_) ? (now_ms - stop_stamp_ms_) : 0ULL;
        last_settle_ms_ = static_cast<uint16_t>(std::min<uint64_t>(settle_dur_ms, 65535ULL));
        last_latch_non_pri_ = non_pri ? 1u : 0u;
        last_latch_df_ = (settle_latch_.start_cframe != 0ULL && has_cf && cframe >= settle_latch_.start_cframe)
            ? static_cast<uint16_t>(std::min<uint64_t>(cframe - settle_latch_.start_cframe, 65535ULL)) : 0u;
        last_latch_ms_ = (settle_latch_.start_ms != 0ULL && now_ms >= settle_latch_.start_ms)
            ? static_cast<uint16_t>(std::min<uint64_t>(now_ms - settle_latch_.start_ms, 65535ULL)) : 0u;
        uint64_t prev_max = stats.diag_settle_ms_max.load(std::memory_order_relaxed);
        while (settle_dur_ms > prev_max &&
               !stats.diag_settle_ms_max.compare_exchange_weak(prev_max, settle_dur_ms, std::memory_order_relaxed)) {}
        clear_pending_settle_latch(/*count_cancel=*/false);
        pending_settle_from_fallback_ = false;
        pending_settle_from_ceiling_  = false;
        pending_settle_repaint_       = false;
        force_settle_reinv_sent_      = false;
        expected_settle_off_          = nullptr;
        settle_target_scope_          = D3D11FlipRect{};
        pending_post_detach_inv_      = D3D11FlipRect{};
        timeout_retries_              = 0u;

        // On the 1500ms emergency ceiling, paint a fresh stock CPU frame BEHIND the still-mounted
        // DComp overlay first (via PWWindow::InvalidateRect + RedrawWindow + GdiFlush + DwmFlush)
        // instead of unmounting DComp over stale pre-pan pixels!
        if (from_ceiling && repaint && settle_h && IsWindow(settle_h)) {
            ScopedTlsBool redraw_guard(in_timeout_redraw_, true);
            invalidate_canvas_window(settle_h, ceil_sc);
            if (!ceil_sc.empty()) {
                RECT r{ ceil_sc.x0, ceil_sc.y0, ceil_sc.x1, ceil_sc.y1 };
                ::RedrawWindow(settle_h, &r, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            } else {
                ::RedrawWindow(settle_h, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            }
            ::GdiFlush();
            dwm_flush_safe();
            dwm_flush_safe();
        }

        gp::SessionEffects eff{};
        session_ = gp::reduce_session(session_, gp::SessionEvent::SettleBlitDone, eff);
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
        canon_settle();             // I-CANON-SETTLE: lease release
        clear_lazy_session_state(); // I-TEARDOWN (UI thread)

        if (repaint) {
            presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
        } else {
            presenter.park_playback_lease();
            if (!post_inv.empty() && settle_h && IsWindow(settle_h)) {
                invalidate_canvas_window(settle_h, post_inv);
            }
        }
        stats.settle_latch_ok.fetch_add(1, std::memory_order_relaxed);
        if (from_ceiling) {
            stats.settle_detaches_timeout.fetch_add(1, std::memory_order_relaxed);
            stats.diag_settle_ceiling.fetch_add(1, std::memory_order_relaxed);
        } else if (from_fb) {
            stats.settle_detaches_fallback.fetch_add(1, std::memory_order_relaxed);
        } else {
            stats.settle_detaches_clean.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    // Returns true if PlaybackLease was parked/detached (caller should bump g_blit_screen_epoch).
    bool on_interactive_idle_tick(
        uint64_t            now_ms,
        bool                any_interactive_held,
        D3D11FlipPresenter& presenter,
        HWND                main_hwnd,
        bool                allow_settle_detach_flush = true,
        bool                allow_sync_timeout_redraw = true
    ) noexcept {
        if ((allow_settle_detach_flush || is_fallback_settle_pending()) &&
            flush_pending_settle_detach(presenter, now_ms, false)) {
            return true;
        }

        if (session_.phase == gp::SessionPhase::SettlePaint || session_.phase == gp::SessionPhase::SettleBlit) {
            if (presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) {
                clear_pending_settle_latch(/*count_cancel=*/false);
                gp::SessionEffects eff{};
                session_ = gp::reduce_session(session_, gp::SessionEvent::SettleBlitDone, eff);
                stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
                force_settle_reinv_sent_      = false;
                expected_settle_off_          = nullptr;
                pending_settle_from_fallback_ = false;
                clear_lazy_session_state();
                return false;
            }
            if (!pending_settle_detach_.load(std::memory_order_acquire) &&
                stop_stamp_ms_ > 0ULL && now_ms >= stop_stamp_ms_ && (now_ms - stop_stamp_ms_) > 250ULL) {
                if (!allow_sync_timeout_redraw) {
                    HWND h = presenter.active_hwnd();
                    if (!h || !IsWindow(h)) h = main_hwnd;
                    const D3D11FlipRect sc = active_settle_scope(presenter);
                    if (h && IsWindow(h)) {
                        if ((now_ms - last_settle_reinv_ms_) >= 50ULL) {
                            last_settle_reinv_ms_ = now_ms;
                            if (!sc.empty()) invalidate_canvas_window(h, sc);
                        }
                        ::PostMessageW(h, WM_NULL, 0, 0);
                    }
                    return false;
                }

                // Paint a fresh full-scope stock CPU frame BEHIND the still-mounted DComp overlay,
                // verifying that BOTH CanvasViewRenderer::Paint and a covering ScreenBlit actually ran
                // before transitioning out of SettlePaint/SettleBlit or parking DComp!
                HWND h = presenter.active_hwnd();
                if (!h || !IsWindow(h)) h = main_hwnd;
                const D3D11FlipRect sc = active_settle_scope(presenter);
                bool repainted_behind = false;
                bool verified_behind  = false;
                timeout_redraw_saw_paint_ = false;
                timeout_redraw_saw_blit_  = false;
                if (h && IsWindow(h)) {
                    ScopedTlsBool redraw_guard(in_timeout_redraw_, true);
                    invalidate_canvas_window(h, sc);
                    if (!sc.empty()) {
                        RECT r{ sc.x0, sc.y0, sc.x1, sc.y1 };
                        repainted_behind = (::RedrawWindow(h, &r, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE) != FALSE);
                    } else {
                        repainted_behind = (::RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE) != FALSE);
                    }
                    verified_behind = repainted_behind && timeout_redraw_saw_paint_ && timeout_redraw_saw_blit_;
                }
                const uint64_t total_elapsed = (now_ms >= stop_stamp_ms_) ? (now_ms - stop_stamp_ms_) : 0ULL;
                if (!verified_behind) {
                    stats.diag_settle_to_no_paint.fetch_add(1ULL, std::memory_order_relaxed);
                    if (timeout_retries_ < 2u && total_elapsed < 1200ULL) {
                        ++timeout_retries_;
                        last_settle_reinv_ms_ = now_ms;
                        if (h && IsWindow(h)) {
                            if (!sc.empty()) invalidate_canvas_window(h, sc);
                            ::PostMessageW(h, WM_NULL, 0, 0);
                        }
                        return false;
                    }
                }

                gp::SessionEffects eff{};
                session_ = gp::reduce_session(session_, gp::SessionEvent::SettleTimeout, eff);
                stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
                interactive_mode_.store(0u, std::memory_order_relaxed);
                force_settle_reinv_sent_      = false;
                expected_settle_off_          = nullptr;
                pending_settle_from_fallback_ = false;
                const D3D11FlipRect post_inv  = pending_post_detach_inv_;
                settle_target_scope_          = D3D11FlipRect{};
                pending_post_detach_inv_      = D3D11FlipRect{};
                timeout_retries_              = 0u;
                canon_settle();
                clear_lazy_session_state();

                HWND settle_h = presenter.active_hwnd();
                ::GdiFlush();
                dwm_flush_safe();
                if (D3D11FlipPresenter::is_non_primary_monitor_hwnd(settle_h)) {
                    if (presenter.wait_target_monitor_vblank(settle_h)) {
                        stats.settle_vblank_ok.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        stats.settle_vblank_fail.fetch_add(1, std::memory_order_relaxed);
                        dwm_flush_safe();
                    }
                    stats.settle_vblank_waits.fetch_add(1, std::memory_order_relaxed);
                }
                dwm_flush_safe();
                if (verified_behind) {
                    presenter.park_playback_lease();
                    if (!post_inv.empty() && settle_h && IsWindow(settle_h)) {
                        invalidate_canvas_window(settle_h, post_inv);
                    }
                } else {
                    presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
                }
                stats.settle_detaches_timeout.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            return false;
        }

        const uint32_t m = interactive_mode_.load(std::memory_order_relaxed);
        if (m < static_cast<uint32_t>(InteractiveMode::Scrub)) return false;
        if (session_.phase != gp::SessionPhase::Playing) {
            interactive_mode_.store(0u, std::memory_order_relaxed);
            return false;
        }
        if (any_interactive_held) {
            interactive_last_ms_.store(now_ms, std::memory_order_relaxed);
            if (should_flush_pending_convergence(converge_, true, now_ms)) {
                HWND h = presenter.active_hwnd();
                if (!h || !IsWindow(h)) h = main_hwnd;
                const D3D11FlipRect sc = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
                if (h && IsWindow(h)) {
                    invalidate_canvas_window(h, sc);
                    stats.gp_converge_posts.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return false;
        }
        converge_.pending = false;
        const uint64_t last_ms = interactive_last_ms_.load(std::memory_order_relaxed);
        const uint64_t grace_ms = (m == static_cast<uint32_t>(InteractiveMode::Scrub))   ? kScrubFlipTailMs :
                                  (m == static_cast<uint32_t>(InteractiveMode::PanZoom)) ? 120ULL : 120ULL;
        if (last_ms == 0ULL || (now_ms >= last_ms && (now_ms - last_ms) >= grace_ms)) {
            interactive_mode_.store(0u, std::memory_order_relaxed);
            on_play_stop(presenter, main_hwnd);
        }
        return false;
    }

    // Immediately initiate settle out of an interactive PanZoom/Scrub lease (e.g. when the user starts
    // drawing a brush stroke right after panning so drawing stays 100% native with zero overlay delay!).
    void force_immediate_settle(D3D11FlipPresenter& presenter, HWND main_hwnd) noexcept {
        if (session_.phase == gp::SessionPhase::Playing &&
            interactive_mode_.load(std::memory_order_relaxed) >= static_cast<uint32_t>(InteractiveMode::Scrub)) {
            interactive_mode_.store(0u, std::memory_order_relaxed);
            on_play_stop(presenter, main_hwnd);
        } else if ((session_.phase == gp::SessionPhase::SettlePaint ||
                    session_.phase == gp::SessionPhase::SettleBlit) &&
                   !pending_settle_detach_.load(std::memory_order_acquire) &&
                   !force_settle_reinv_sent_) {
            force_settle_reinv_sent_ = true;
            last_settle_reinv_ms_    = GetTickCount64();
            HWND h = presenter.active_hwnd();
            if (!h || !IsWindow(h)) h = main_hwnd;
            const D3D11FlipRect sc = active_settle_scope(presenter);
            if (h && IsWindow(h) && !sc.empty()) {
                invalidate_canvas_window(h, sc);
            }
        }
    }

    // Motion-gated scrub LOD refine (UI thread): once the scrub stopped moving (cursor paused > kScrubMotionMs with
    // LMB held, or LMB released) and the last Scrub frame was a coarser preview / partially materialized, invalidate
    // the canvas so E82 renders the crisp LOD-0 frame on the GPU. Rate-limited (one per 33 ms) and bounded (6 tries
    // per pending preview) so a frame whose tiles keep deferring can never invalidate forever. true = invalidated.
    static constexpr uint64_t kScrubRefineMinGapMs  = 33ULL;
    static constexpr uint32_t kScrubRefineMaxTries  = 6u;
    bool maybe_refine_paused_scrub(uint64_t now_ms, bool scrub_in_motion, D3D11FlipPresenter& presenter, HWND main_hwnd) noexcept {
        if (!scrub_refine_pending_ || scrub_in_motion) return false;
        if (session_.phase != gp::SessionPhase::Playing ||
            interactive_mode_.load(std::memory_order_relaxed) != static_cast<uint32_t>(InteractiveMode::Scrub)) {
            scrub_refine_pending_ = false;
            return false;
        }
        if (scrub_refine_attempts_ >= kScrubRefineMaxTries) { scrub_refine_pending_ = false; return false; }
        if (last_scrub_refine_ms_ != 0ULL && now_ms >= last_scrub_refine_ms_ && (now_ms - last_scrub_refine_ms_) < kScrubRefineMinGapMs) {
            return false;
        }
        HWND h = presenter.active_hwnd();
        if (!h || !IsWindow(h)) h = main_hwnd;
        if (!h || !IsWindow(h)) return false;
        const D3D11FlipRect sc = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
        scrub_refine_pending_ = false;   // the refined paint re-arms it if it is still a preview
        ++scrub_refine_attempts_;
        last_scrub_refine_ms_ = now_ms ? now_ms : 1ULL;
        invalidate_canvas_window(h, sc);
        stats.gp_scrub_refines.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool scrub_refine_pending() const noexcept { return scrub_refine_pending_; }
    void debug_set_scrub_refine_pending(bool v) noexcept { scrub_refine_pending_ = v; if (v) scrub_refine_attempts_ = 0u; }

    gp::SessionPhase phase() const noexcept { return session_.phase; }

    void note_main_canvas_renderer(void* renderer, void* canvas_model) noexcept {
        if (!renderer) return;
        last_main_renderer_.store(renderer, std::memory_order_release);
        if (canvas_model) last_main_model_.store(canvas_model, std::memory_order_release);
    }

    // CPU-side staging is real RAM: never part of the dedicated-VRAM exemption (any thread: atomics only).
    uint64_t e82_dedicated_vram_bytes() const noexcept {
        const uint64_t r = stats.gp_vram_residue.load(std::memory_order_relaxed);
        const uint64_t s = stats.gp_vram_staging_bytes.load(std::memory_order_relaxed);
        return (r > s) ? (r - s) : 0ULL;
    }

    uint64_t stale_tile_fallbacks() const noexcept { return engine_.stale_tile_fallbacks(); }
    uint64_t mip_l0_stale_rejects() const noexcept { return tile_src_.mip_l0_stale_rejects(); }
    uint64_t mip_lk4_checks() const noexcept { return tile_src_.mip_lk4_checks(); }
    uint64_t mip_evict_rejects() const noexcept { return tile_src_.mip_evict_rejects(); }
    uint16_t last_settle_ms() const noexcept { return last_settle_ms_; }
    uint16_t last_latch_df() const noexcept { return last_latch_df_; }
    uint16_t last_latch_ms() const noexcept { return last_latch_ms_; }
    uint8_t  last_latch_non_pri() const noexcept { return last_latch_non_pri_; }
    uint8_t  last_lod_k() const noexcept { return static_cast<uint8_t>(stats.last_lod.load(std::memory_order_relaxed)); }
    void request_immediate_pan_settle() noexcept {
        if (interactive_mode_.load(std::memory_order_relaxed) == static_cast<uint32_t>(InteractiveMode::PanZoom)) {
            interactive_last_ms_.store(0ULL, std::memory_order_release);
        }
    }

    void set_csp_mem_state(uint64_t mem_limit_bytes, uint64_t priv_usage_bytes) noexcept {
        csp_mem_limit_bytes_.store(mem_limit_bytes, std::memory_order_relaxed);
        csp_priv_usage_bytes_.store(priv_usage_bytes, std::memory_order_relaxed);
    }

    void on_canvas_model_destroyed(void* canvas_model, D3D11FlipPresenter& presenter) noexcept {
        if (!canvas_model) return;
        wait_and_cancel_preplan();
        invalidate_same_frame_reuse();
        clear_doc_te_bloom();
        scene_reader_.clear_surface_cache();
        void* expected = canvas_model;
        if (last_main_model_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
            last_main_renderer_.store(nullptr, std::memory_order_release);
        }
        clear_lazy_session_state();
        last_logged_rej_key_ = 0ULL;
        rej_log_count_       = 0u;
        const uint64_t dead_id = reinterpret_cast<uint64_t>(canvas_model);
        if (play_refused_doc_ == dead_id) play_refused_doc_ = 0ULL;
        if (session_fallback_doc_ == dead_id) session_fallback_doc_ = 0ULL;
        if (session_.doc_id == dead_id || last_rendered_doc_id_ == dead_id) {
            // Only the document that owns the overlay may drop its settle: closing another tab must not strand it.
            clear_pending_settle_latch(/*count_cancel=*/false);
            pending_settle_from_fallback_ = false;
            gp::SessionEffects eff{};
            session_ = gp::reduce_session(session_, gp::SessionEvent::DisableOrStockMode, eff);
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
            engine_.release_all();
            bump_pose_salt(); // E82 pose cache: every pose page died with the arenas
            presenter.release_idle_canvas_slots();
            stats.vram_bytes.store(0ULL, std::memory_order_relaxed);
            last_rendered_doc_id_ = 0ULL;
        }
    }

    PlayStartGuard on_play_start(void* play_settings, D3D11FlipPresenter& presenter, void* fallback_ren = nullptr) noexcept {
        wait_and_cancel_preplan();
        invalidate_same_frame_reuse();
        PlayStartGuard guard{};
        play_refused_doc_ = 0ULL;
        stats.play_starts_seen.fetch_add(1, std::memory_order_relaxed);
        if (!is_enabled() || !scene_reader_.ready()) { stats.init_fail_step.store(201u, std::memory_order_relaxed); return guard; }

        void* ren = last_main_renderer_.load(std::memory_order_acquire);
        if (!ren) ren = fallback_ren;
        if (!ren) { stats.init_fail_step.store(202u, std::memory_order_relaxed); return guard; }

        void* model = nullptr; void* model_ctrl = nullptr;
        void* root  = nullptr; void* layer_ren  = nullptr;
        int32_t cw = 0, ch = 0;
        if (!scene_reader_.lock_root_from_renderer_seh(ren, model, model_ctrl, root, layer_ren, cw, ch)) {
            stats.init_fail_step.store(203u, std::memory_order_relaxed);
            return guard;
        }

        update_mask_materializer(layer_ren);

        uint32_t l_tot = 0u, l_vis = 0u;
        const bool eligible = scene_reader_.build_scene(
            model, root, layer_ren, cw, ch, 0, /*census_all_cels=*/true,
            scene_scratch_, surf_scratch_, l_tot, l_vis
        );
        if (model_ctrl) {
            if (auto fn_dtor = g_sym_table.helper_fn<CspSceneReader::Void1Fn>("SharedPtr::Dtor")) {
                BoostSharedPtr tmp{ static_cast<uint8_t*>(model), static_cast<uint8_t*>(model_ctrl) };
                fn_dtor(&tmp);
            }
        }

        stats.last_layers_total.store(l_tot, std::memory_order_relaxed);
        stats.last_layers_visible.store(l_vis, std::memory_order_relaxed);
        stats.last_reject_mask.store(scene_scratch_.ineligible.feature_mask, std::memory_order_relaxed);
        stats.last_play_reject_mask.store(scene_scratch_.ineligible.feature_mask, std::memory_order_relaxed);
        stats.last_play_reject_branch.store(scene_scratch_.ineligible.reject_branch, std::memory_order_relaxed);
        stats.last_play_reject_feature.store(scene_scratch_.ineligible.reject_feature, std::memory_order_relaxed);
        stats.last_play_reject_flags.store(scene_scratch_.ineligible.reject_layer_flags, std::memory_order_relaxed);
        stats.last_play_reject_cb50_rva.store(scene_scratch_.ineligible.reject_cb50_rva, std::memory_order_relaxed);
        stats.last_play_reject_depth.store(scene_scratch_.ineligible.reject_depth, std::memory_order_relaxed);
        stats.last_play_reject_fmt.store(scene_scratch_.ineligible.reject_fmt_pack, std::memory_order_relaxed);
        stats.last_play_reject_cz.store(scene_scratch_.ineligible.reject_cz_pack, std::memory_order_relaxed);
        note_lowering_telemetry(scene_scratch_);

        if (!eligible) {
            log_rejection_once("play", scene_scratch_.ineligible, l_vis, l_tot);
            gp::SessionEffects eff{};
            session_ = gp::reduce_session(session_, gp::SessionEvent::PlayStartRefused, eff);
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            // Immediately release + flush + trim any stale Engine 82 VRAM from a previous document
            // BEFORE CSP's CPU pre-render loop runs so WDDM PrivateUsage does not push CSP into SWP_0!
            if (engine_.pool_stats().vram_bytes_allocated > 0ULL) {
                // A scrub overlay may still be up (its 750 ms tail). Settle it normally instead of dropping it over the
                // picture from before the scrub; the swapchain keeps its frame, so the tile pools can go right away.
                on_play_stop(presenter, presenter.active_hwnd());
                engine_.release_all();
                bump_pose_salt(); // E82 pose cache: every pose page died with the arenas
                note_vram_telemetry();
                stats.vram_bytes.store(0ULL, std::memory_order_relaxed);
            }
            // on_canvas_paint(Playback) must not re-arm & thrash VRAM during this refused playback. Kept apart from
            // session_fallback_doc_, which on_play_stop above clears; the next stop / start clears this one.
            play_refused_doc_ = reinterpret_cast<uint64_t>(model);
            return guard;
        }

        if (!presenter.ensure_device() || !run_gpu_selftest(presenter) ||
            !ensure_engine_ready(presenter, cw, ch) || !rearm_vram_budget(presenter, cw, ch)) {
            return guard;
        }

        LARGE_INTEGER q0{}; QueryPerformanceCounter(&q0);
        play_start_qpc_.store(static_cast<uint64_t>(q0.QuadPart), std::memory_order_release);
        last_active_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        stats.session_frame_count.store(0u, std::memory_order_relaxed);
        stats.reuse_miss_mask.store(0u, std::memory_order_relaxed);
        first_frame_recorded_ = false;
        session_fallback_doc_ = 0ULL;
        session_start_mip_l0s_ = mip_l0_stale_rejects();
        gp::SessionEffects eff{};
        session_ = gp::reduce_session(session_, gp::SessionEvent::PlayStartEligible, eff);
        session_.doc_id = reinterpret_cast<uint64_t>(model);
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
        stats.play_starts_armed.fetch_add(1, std::memory_order_relaxed);
        pose_arm_pending_ = true; // E82 pose cache: arm audit + admission reset at the next paint

        if (play_settings) {
            int32_t saved = 0;
            if (mask_render_before_playing_seh(play_settings, saved)) {
                guard.field_ptr   = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(play_settings) + 0x24);
                guard.saved_value = saved;
                guard.suppressed  = true;
                if (saved != 0) {
                    stats.play_starts_prerender_bypassed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        return guard;
    }

    void on_play_stop(D3D11FlipPresenter& presenter, HWND main_hwnd) noexcept {
        wait_and_cancel_preplan();
        invalidate_same_frame_reuse();
        canon_settle(); // I-CANON-SETTLE: CSP repaints the stopped frame from fresh 3D tiles
        // Issue #93: clear surface_cache_ and doc_te_bloom_ between gestures/sessions so new layers,
        // cel switches, undo/redo, or strokes committed while idle always rescan fresh Level-0 occupancy.
        // Keep doc_te_ranges_ valid across idle settles so WM_PAINT writes to window_off/scratch never
        // pollute seq_table (release_all() and doc-change/rebuild still clear/replace it).
        scene_reader_.clear_surface_cache();
        session_fallback_doc_ = 0ULL;
        play_refused_doc_     = 0ULL;
        interactive_mode_.store(0u, std::memory_order_relaxed);
        // Keep ensured_rects_ keyed by (content_gen, tile_write_seq) across idle/settle so chained
        // pan/zoom/rotate strokes on an unchanged frame skip redundant EnsureRendered calls!
        release_adjust_session_state(); // PR 2A I-TEARDOWN: probe scratch dies on the UI thread
        last_logged_rej_key_ = 0ULL;
        rej_log_count_       = 0u;
        if (session_.phase == gp::SessionPhase::Idle) return;
        if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease) {
            const D3D11FlipRect sc_q = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
            if (!sc_q.empty()) presenter.queue_mirror_sample_16(sc_q);
        }
        gp::SessionEffects eff{};
        session_ = gp::reduce_session(session_, gp::SessionEvent::PlayStop, eff);
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
        stop_stamp_ms_           = GetTickCount64();
        last_settle_reinv_ms_    = stop_stamp_ms_;
        force_settle_reinv_sent_ = false;
        settle_target_scope_     = D3D11FlipRect{};
        pending_post_detach_inv_ = D3D11FlipRect{};
        timeout_retries_         = 0u;
        if (eff.invalidate_canvas && main_hwnd && IsWindow(main_hwnd)) {
            const D3D11FlipRect sc = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
            invalidate_canvas_window(main_hwnd, sc);
        } else if (eff.release_lease) {
            presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
        }
    }

    // UI thread ONLY (called at end of detour_timeline_emit_frame): snapshots the newly emitted
    // frame's scene and kicks off background CPU planning + tile staging + resample page-table prep
    // while CSP finishes Timeline UI updates and waits for WM_PAINT!
    template <typename LeafPoolT>
    void kick_async_preplan(
        uint64_t            content_gen,
        uint64_t            tile_write_seq,
        D3D11FlipPresenter& presenter,
        LeafPoolT&          leaf_pool,
        uint32_t            max_threads
    ) noexcept {
        if (!is_enabled() || session_.phase != gp::SessionPhase::Playing) return;
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::GpuPlayback)) return;
        if (want_parity_dump_.load(std::memory_order_relaxed)) return;
        if (last_rendered_win_.empty() || last_rendered_doc_id_ == 0ULL) return;
        if (!engine_.is_ready() || engine_.device_gen() != last_rendered_dev_gen_) return;
        if (content_gen == 0ULL) return;
        // If g_orig_timeline_emit_frame already painted this exact frame synchronously,
        // do NOT kick a redundant preplan — let any duplicate WM_PAINT hit Same-Frame Reuse in <10 us!
        if (content_gen == last_rendered_content_gen_ &&
            tile_write_seq == last_rendered_tile_seq_ &&
            last_rendered_exact_) {
            return;
        }

        void* ren = last_main_renderer_.load(std::memory_order_acquire);
        if (!ren) return;

        wait_and_cancel_preplan();
        apply_pose_config_ui();   // E82 pose cache (I-UI-ORDER: no worker running)
        fill_pose_ctx(true, last_rendered_win_, content_gen, tile_write_seq);

        void* model = nullptr; void* model_ctrl = nullptr;
        void* root  = nullptr; void* layer_ren  = nullptr;
        int32_t cw = 0, ch = 0;
        if (!scene_reader_.lock_root_from_renderer_seh(ren, model, model_ctrl, root, layer_ren, cw, ch)) {
            return;
        }
        const uint64_t doc_id = reinterpret_cast<uint64_t>(model);
        if (doc_id != session_.doc_id || doc_id != last_rendered_doc_id_ ||
            cw != last_rendered_cw_ || ch != last_rendered_ch_) {
            release_model_sp(model, model_ctrl);
            return;
        }

        uint32_t l_tot = 0u, l_vis = 0u;
        uint64_t surf_hits = 0ULL;
        const bool eligible = scene_reader_.build_scene(
            model, root, layer_ren, cw, ch, last_rendered_hide_draft_,
            /*census_all_cels=*/false,
            pre_scene_, pre_surfaces_, l_tot, l_vis,
            tile_write_seq, &surf_hits, content_gen
        );
        if (surf_hits > 0ULL) stats.surface_cache_hits.fetch_add(surf_hits, std::memory_order_relaxed);
        // PR 4 (I-UI-ORDER): the previous pre-plan was cancelled above and the worker is not running yet;
        // pre_scene_'s handles come from this build_scene.
        maybe_materialize_ahead(pre_scene_, last_rendered_win_);
        // Section 4.11: with every pose tile of the window resident the worker compiles the frame and the UI thread
        // only finishes it; a cold pose, a pending audit, a non-pose always-ensure layer or ProxyFx stays on the UI.
        if (!eligible || needs_ui_materialize(pre_scene_, pre_surfaces_, last_rendered_win_) || pose_audit_due(pre_scene_, pre_surfaces_)) {
            // I-UI-ORDER: animated lazy caches must be EnsureRendered on the UI thread first; a pre-plan
            // could only ever fail preplan_match, so do not spend the worker on it.
            release_model_sp(model, model_ctrl);
            return;
        }
        // PR 2A (I-UI-ORDER): bake / recheck LUTs here, after wait_and_cancel_preplan() and before the worker.
        if (!resolve_adjust_for(pre_scene_)) {
            release_model_sp(model, model_ctrl);
            return;
        }
        update_doc_te_bloom(doc_id, pre_surfaces_);
        latest_colorize_h_ = pre_scene_.colorize_hash; // PR 1D (I-KEY-COMPLETE)
        latest_adjust_h_   = pre_scene_.adjust_hash;   // PR 2A (I-KEY-COMPLETE)

        gp::CompileOptions copt{};
        copt.enable_memo      = true;
        copt.enable_occlusion = true;
        copt.enable_root_skip = true;
        copt.premul_output    = true;
        copt.policy_hash      = scene_reader_.policy().policy_hash();

        if (!engine_.prepare_async_preplan(pre_scene_, pre_surfaces_, last_rendered_win_, tile_src_, copt, pre_job_)) {
            release_model_sp(model, model_ctrl);
            return;
        }

        const uint32_t phys = detect_physical_core_count();
        const uint32_t n_threads = std::max<uint32_t>(1u, std::min<uint32_t>(max_threads, phys));

        ensure_preplan_worker();
        if (!preplan_thread_.joinable() || !preplan_state_) {
            engine_.cancel_preplan(pre_job_);
            release_model_sp(model, model_ctrl);
            return;
        }
        pre_model_       = model;
        pre_model_ctrl_  = model_ctrl;
        pre_doc_id_      = doc_id;
        pre_content_gen_ = content_gen;
        pre_tile_seq_    = tile_write_seq;
        pre_colorize_h_  = pre_scene_.colorize_hash;
        pre_adjust_h_    = pre_scene_.adjust_hash;
        pre_pose_sig_    = pose_ctx_sig();
        pre_layers_tot_  = l_tot;
        pre_layers_vis_  = l_vis;
        pre_pool_ctx_    = &leaf_pool;
        pre_threads_     = n_threads;
        pre_dispatch_fn_ = [](void* pctx, int32_t cnt, void (*inv)(void*, int32_t), void* pay, uint32_t nt) noexcept {
            static_cast<LeafPoolT*>(pctx)->dispatch_leaf(cnt, inv, pay, nt);
        };

        pose_ctx_quiet_ = false; // E82 pose hygiene: the worker owns the pool from here (no admission eviction)
        {
            std::lock_guard<std::mutex> lk(preplan_state_->mtx);
            preplan_state_->has_job = true;
            preplan_state_->busy    = true;
        }
        preplan_state_->cv.notify_one();
        stats.async_preplan_kicks.fetch_add(1, std::memory_order_relaxed);
        (void)presenter;
    }

    bool is_main_canvas_renderer_ptr(const void* self) const noexcept {
        return self != nullptr && self == last_main_renderer_.load(std::memory_order_acquire);
    }

    // Skip secondary views (Navigator / Sub View) even when main-canvas BypassCpuPaint already set
    // tl_gpu_vp.active earlier in the same WM_PAINT, preventing secondary CPU paints from polluting
    // active GPU viewport overlay capture.
    bool try_skip_secondary_while_gpu_vp_active(
        void* self, void* canvas_dc, const int32_t* dirty_cli_rect, void* win_off
    ) noexcept {
        if (!self || !canvas_dc || !dirty_cli_rect || !scene_reader_.ready() || !is_playing_or_armed()) return false;
        CspSceneReader::ViewSnapshot snap{};
        uint32_t snap_fail = 0u;
        const bool snap_ok = scene_reader_.capture_view_snapshot_seh(self, canvas_dc, dirty_cli_rect, win_off, snap, snap_fail);
        struct SnapGuard {
            const CspSceneReader* r;
            CspSceneReader::ViewSnapshot* s;
            ~SnapGuard() noexcept { r->release_snapshot(*s); }
        } sguard{ &scene_reader_, &snap };
        const uint64_t doc_id = snap_ok ? reinterpret_cast<uint64_t>(snap.canvas_model) : 0ULL;
        if (should_e82_skip_secondary(
                snap_ok, snap.is_main_view, true,
                doc_id, session_.doc_id, win_off, self,
                last_main_renderer_.load(std::memory_order_acquire))) {
            stats.navigator_skips.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    template <typename PoolT>
    PaintVerdict on_canvas_paint(
        void*                   self,
        void*                   canvas_dc,
        const int32_t*          dirty_cli_rect,
        void*                   win_off,
        InteractiveMode         req_mode,
        bool                    full_window_flip_on,
        D3D11FlipPresenter&     presenter,
        PoolT&                  pool,
        uint32_t                max_threads,
        GpuViewportFrameParams& out_vp_params,
        bool&                   out_expect_settle_blit,
        uint64_t                content_gen = 0ULL,
        uint64_t                tile_write_seq = 0ULL,
        bool                    pan_input_active = false,
        bool                    scrub_in_motion = true,
        bool                    fresh_gesture_input = true
    ) noexcept {
        out_expect_settle_blit = false;
        if (in_timeout_redraw_) {
            if (self && canvas_dc && dirty_cli_rect && scene_reader_.ready()) {
                CspSceneReader::ViewSnapshot tsnap{};
                uint32_t tfail = 0u;
                if (scene_reader_.capture_view_snapshot_seh(self, canvas_dc, dirty_cli_rect, win_off, tsnap, tfail)) {
                    const D3D11FlipRect tsc = active_settle_scope(presenter);
                    if (tsnap.settle_geom_valid && tsnap.is_main_view &&
                        (tsc.empty() || is_e82_full_settle_paint(tsnap.eff_cli_rc, tsc))) {
                        timeout_redraw_saw_paint_ = true;
                    }
                }
                scene_reader_.release_snapshot(tsnap);
            }
            return PaintVerdict::FallbackStock;
        }
        if (!self || !canvas_dc || !dirty_cli_rect || !scene_reader_.ready()) {
            return PaintVerdict::FallbackStock;
        }
        // I-UI-TOKEN: CanvasViewRenderer::Paint only runs on CSP's UI thread; latch it once.
        if (ui_tid_ == 0u) ui_tid_ = static_cast<uint32_t>(GetCurrentThreadId());
        const bool want_gpu_raw = (req_mode != InteractiveMode::None);
        const bool in_settle_phase =
            (session_.phase == gp::SessionPhase::SettlePaint ||
             session_.phase == gp::SessionPhase::SettleBlit);
        bool want_gpu = want_gpu_raw;
        if (in_settle_phase && want_gpu_raw && !should_reengage_gpu_during_settle(want_gpu_raw, fresh_gesture_input)) {
            want_gpu = false;
            stats.settle_tail_reengage_blocked.fetch_add(1, std::memory_order_relaxed);
        }
        if (want_gpu && !pending_settle_from_fallback_) {
            // Re-engaging GPU before a pending settle detach fires: keep DComp visual seamlessly.
            clear_pending_settle_latch(/*count_cancel=*/true);
            pending_settle_from_fallback_ = false;
        }

        CspSceneReader::ViewSnapshot snap{};
        uint32_t snap_fail = 0u;
        const bool snap_ok = scene_reader_.capture_view_snapshot_seh(self, canvas_dc, dirty_cli_rect, win_off, snap, snap_fail);
        if (!snap_ok && snap_fail != 0u && (want_gpu || session_.phase != gp::SessionPhase::Idle)) {
            stats.init_fail_step.store(snap_fail, std::memory_order_relaxed);
            if (snap.view_inelig != 0u) stats.last_reject_mask.store(snap.view_inelig, std::memory_order_relaxed);
        }
        struct SnapGuard {
            const CspSceneReader* r;
            CspSceneReader::ViewSnapshot* s;
            ~SnapGuard() noexcept { r->release_snapshot(*s); }
        } sguard{ &scene_reader_, &snap };

        // Always latch the main canvas renderer once identified, even if a transient view check
        // (Light Table fail=109, UI occlusion fail=117, etc.) rejects this specific paint!
        if (snap.is_main_view && snap.canvas_model != nullptr) {
            note_main_canvas_renderer(self, snap.canvas_model);
        }

        if (!is_enabled()) {
            if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease) {
                presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
            }
            return PaintVerdict::FallbackStock;
        }

        // Issue #111: resolve the mounted DComp scope so settle only accepts a FULL-SCOPE CPU paint.
        auto resolve_settle_scope = [&]() noexcept -> D3D11FlipRect {
            D3D11FlipRect sc = presenter.scope_rect();
            if (sc.empty()) sc = last_scope_rc_;
            if (sc.empty() && snap.vp.clip_x1 > snap.vp.clip_x0 && snap.vp.clip_y1 > snap.vp.clip_y0) {
                sc = D3D11FlipRect{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
            }
            return sc;
        };

        // PR 2B: Color Profile Proofing. The 52^3 LUT bakes in budgeted chunks on EVERY main-view paint
        // (stock paints included), so a proofed view is ready by the next GPU session; display-only layers
        // re-composited by CSP's proof pass force Stock during the walk (Gate G5 C2).
        scene_reader_.set_proof_disp_check(snap.is_main_view && snap.proof.active && (snap.proof.mask132c & 0xEu) != 0u);
        const gp::ProofVerdict proof_v = (snap.is_main_view && snap.proof.active) ? step_proof_bake(snap.proof)
                                                                                    : gp::ProofVerdict::Off;
        if (snap.is_main_view) {
            stats.gp_proof_active.store(snap.proof.active ? 1u : 0u, std::memory_order_relaxed);
            stats.gp_proof_state.store(static_cast<uint32_t>(proof_v), std::memory_order_relaxed);
        }

        // If a new GPU gesture (Playback/Scrub/PanZoom/LiveBrush) starts during SettlePaint/SettleBlit,
        // immediately re-engage GPU instead of stalling on a multi-second CPU settle!
        if (!want_gpu && (session_.phase == gp::SessionPhase::SettlePaint || session_.phase == gp::SessionPhase::SettleBlit)) {
            if (presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) {
                gp::SessionEffects eff{};
                session_ = gp::reduce_session(session_, gp::SessionEvent::SettleBlitDone, eff);
                stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
                clear_pending_settle_latch(/*count_cancel=*/false);
                pending_settle_from_fallback_ = false;
                force_settle_reinv_sent_      = false;
                expected_settle_off_          = nullptr;
                return PaintVerdict::FallbackStock;
            }
            D3D11FlipRect sc = resolve_settle_scope();
            const D3D11FlipRect cur_sc{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
            D3D11FlipRect reinv_sc = sc;
            if (snap.settle_geom_valid && snap.is_main_view && should_abort_settle_on_scope_change(sc, cur_sc)) {
                // Keep DComp mounted while CSP renders the updated bounds behind the overlay (never detach
                // before g_orig_canvas_view_paint updates window_off!). Retarget settle coverage to `cur_sc`
                // and refresh the union `u` after parking so any newly uncovered strip also repaints cleanly.
                stats.diag_settle_scope_moved.fetch_add(1ULL, std::memory_order_relaxed);
                stats.diag_settle_scope_abort_deferred.fetch_add(1ULL, std::memory_order_relaxed);
                const D3D11FlipRect u{
                    std::min<int32_t>(sc.x0, cur_sc.x0),
                    std::min<int32_t>(sc.y0, cur_sc.y0),
                    std::max<int32_t>(sc.x1, cur_sc.x1),
                    std::max<int32_t>(sc.y1, cur_sc.y1)
                };
                settle_target_scope_     = cur_sc;
                pending_post_detach_inv_ = u;
                sc                       = cur_sc;
                reinv_sc                 = u;
            }
            if (snap.settle_geom_valid && snap.is_main_view && is_e82_full_settle_paint(snap.eff_cli_rc, sc)) {
                if (session_.phase == gp::SessionPhase::SettlePaint) {
                    gp::SessionEffects eff{};
                    session_ = gp::reduce_session(session_, gp::SessionEvent::SettlePaintDone, eff);
                    stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
                }
                expected_settle_off_   = snap.vp.window_off;
                out_expect_settle_blit = true;
            } else if (!pending_settle_detach_.load(std::memory_order_acquire) &&
                       snap.settle_geom_valid && snap.is_main_view) {
                // Partial dirty_cli_rect (cursor ring / ruler strip / hover): keep DComp mounted and
                // rate-limit full-scope re-invalidation so cursor/hover paints settle promptly without spinning!
                stats.settle_partial_skips.fetch_add(1, std::memory_order_relaxed);
                const uint64_t now_ms = GetTickCount64();
                if ((now_ms - last_settle_reinv_ms_) >= 50ULL) {
                    last_settle_reinv_ms_ = now_ms;
                    HWND h = presenter.active_hwnd();
                    if (h && IsWindow(h) && !reinv_sc.empty()) {
                        invalidate_canvas_window(h, reinv_sc);
                    }
                }
            }
            return PaintVerdict::FallbackStock;
        }

        if (!want_gpu && session_.phase == gp::SessionPhase::Playing) {
            const D3D11FlipRect sc = resolve_settle_scope();
            if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease &&
                snap.settle_geom_valid && snap.is_main_view && is_e82_full_settle_paint(snap.eff_cli_rc, sc)) {
                // Direct single-pass settle: THIS paint already covers the full scope, so complete
                // Playing -> SettlePaint -> SettleBlit on this paint instead of re-invalidating!
                wait_and_cancel_preplan();
                invalidate_same_frame_reuse();
                canon_settle();
                scene_reader_.clear_surface_cache();
                if (!sc.empty()) presenter.queue_mirror_sample_16(sc);
                session_fallback_doc_ = 0ULL;
                interactive_mode_.store(0u, std::memory_order_relaxed);
                release_adjust_session_state();
                last_logged_rej_key_ = 0ULL;
                rej_log_count_       = 0u;
                gp::SessionEffects eff{};
                session_ = gp::reduce_session(session_, gp::SessionEvent::PlayStop, eff);
                session_ = gp::reduce_session(session_, gp::SessionEvent::SettlePaintDone, eff);
                stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
                stop_stamp_ms_           = GetTickCount64();
                force_settle_reinv_sent_ = false;
                expected_settle_off_     = snap.vp.window_off;
                out_expect_settle_blit   = true;
                return PaintVerdict::FallbackStock;
            }
            on_play_stop(presenter, presenter.active_hwnd());
            return PaintVerdict::FallbackStock;
        }

        if (!want_gpu && session_.phase != gp::SessionPhase::Armed) {
            return PaintVerdict::FallbackStock;
        }

        const uint64_t doc_id = reinterpret_cast<uint64_t>(snap.canvas_model);
        if (snap_ok && !snap.is_main_view) {
            if (should_e82_skip_secondary(
                    snap_ok, snap.is_main_view, is_playing_or_armed(),
                    doc_id, session_.doc_id, win_off, self,
                    last_main_renderer_.load(std::memory_order_acquire))) {
                stats.navigator_skips.fetch_add(1, std::memory_order_relaxed);
                return PaintVerdict::SkipSecondary;
            }
            return PaintVerdict::FallbackStock;
        }

        const D3D11FlipRect fb_scope = resolve_settle_scope();
        const bool this_paint_covers_scope = snap.settle_geom_valid && snap.is_main_view && is_e82_full_settle_paint(snap.eff_cli_rc, fb_scope);
        const bool is_playback_req = (req_mode == InteractiveMode::Playback);

        if (!snap_ok || !snap.root_layer) {
            fallback_to_stock(doc_id, presenter, is_playback_req, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            return PaintVerdict::FallbackStock;
        }

        if (is_playback_req && play_refused_doc_ != 0ULL && play_refused_doc_ == doc_id) {
            fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            return PaintVerdict::FallbackStock;
        }
        if (fallback_latched(doc_id, is_playback_req, GetTickCount64())) {
            // An overlay that is still up shows the last GPU frame: this CPU paint is what takes it down.
            if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease) {
                fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            }
            return PaintVerdict::FallbackStock;
        }
        // Nothing could be shown right now (display driver recovering, DirectComposition backing off): stay on the CPU
        // instead of rendering a frame that has nowhere to go.
        if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::None && !presenter.can_attach_now()) {
            fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            return PaintVerdict::FallbackStock;
        }

        // Fast skip for lightweight documents during LiveBrush so simple canvases stay 100% native GDI
        if (req_mode == InteractiveMode::LiveBrush &&
            session_.phase == gp::SessionPhase::Idle &&
            light_brush_doc_id_ == doc_id &&
            light_brush_scene_gen_ == content_gen) {
            return PaintVerdict::FallbackStock;
        }

        bool just_armed = false;
        if ((session_.phase == gp::SessionPhase::Idle ||
             session_.phase == gp::SessionPhase::SettlePaint ||
             session_.phase == gp::SessionPhase::SettleBlit) && want_gpu) {
            just_armed = (session_.phase == gp::SessionPhase::Idle);
            // For LiveBrush starting from Idle, pre-check whether the document is heavy enough
            // (>=16 visible layers or animated keyframe affines) BEFORE arming/attaching DComp!
            if (req_mode == InteractiveMode::LiveBrush && session_.phase == gp::SessionPhase::Idle) {
                uint32_t probe_tot = 0u, probe_vis = 0u;
                pose_ctx_quiet_ = false; // a pre-plan worker may still own the pool: admission never evicts here
                const bool probe_elig = scene_reader_.build_scene(
                    snap.canvas_model, snap.root_layer, snap.layer_ren,
                    snap.canvas_w, snap.canvas_h, snap.hide_draft,
                    /*census_all_cels=*/false,
                    scene_scratch_, surf_scratch_, probe_tot, probe_vis,
                    tile_write_seq, nullptr
                );
                if (!probe_elig) {
                    light_brush_doc_id_    = doc_id;
                    light_brush_scene_gen_ = content_gen;
                    return PaintVerdict::FallbackStock;
                }
                if (probe_vis < 16u && scene_scratch_.affines.empty() && scene_scratch_.homographies.empty()) {
                    light_brush_doc_id_    = doc_id;
                    light_brush_scene_gen_ = content_gen;
                    return PaintVerdict::FallbackStock;
                }
            }
            if (session_.phase == gp::SessionPhase::Idle) {
                LARGE_INTEGER q0{}; QueryPerformanceCounter(&q0);
                play_start_qpc_.store(static_cast<uint64_t>(q0.QuadPart), std::memory_order_release);
                first_frame_recorded_ = false;
                session_start_mip_l0s_ = mip_l0_stale_rejects();
            }
            gp::SessionEffects eff{};
            session_ = gp::reduce_session(session_, gp::SessionEvent::PlayStartEligible, eff);
            session_.doc_id          = doc_id;
            force_settle_reinv_sent_ = false;
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            if (just_armed) pose_arm_pending_ = true; // E82 pose cache: session arm
        } else if (session_.doc_id != 0ULL && session_.doc_id != doc_id) {
            clear_lazy_session_state();
            fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            return PaintVerdict::FallbackStock;
        }

        const bool need_cap_grow = engine_.is_ready() && [&]() noexcept {
            const auto cur = engine_.frame_caps();
            const auto req = current_frame_caps(snap.canvas_w, snap.canvas_h);
            return req.cap_w > cur.cap_w || req.cap_h > cur.cap_h;
        }();
        // The self-test first: its small engine and the real one together may not fit on a small card.
        if (!presenter.ensure_device() || !run_gpu_selftest(presenter) ||
            !ensure_engine_ready(presenter, snap.canvas_w, snap.canvas_h) ||
            ((just_armed || need_cap_grow) && !rearm_vram_budget(presenter, snap.canvas_w, snap.canvas_h))) {
            fallback_to_stock(doc_id, presenter);
            return PaintVerdict::FallbackStock;
        }

        // PR 2B: an active proof renders only through a certified, resident proof LUT (plan_proof is the sole
        // decision point); every out_vp_params copy of snap.vp below carries it into vp_ps_.
        if (snap.proof.active) {
            const gp::ProofVerdict pv = use_proof_lut(snap.proof, proof_v, presenter);
            const gp::LayerPlan pp = gp::plan_proof(pv, policy_for_proof());
            if (pp.rejected()) {
                stats.gp_proof_state.store(static_cast<uint32_t>(pv), std::memory_order_relaxed);
                stats.last_reject_mask.store(pp.inelig, std::memory_order_relaxed);
                fallback_to_stock(doc_id, presenter);
                return PaintVerdict::FallbackStock;
            }
            snap.vp.proof_lut_srv = engine_.proof_srv();
            snap.vp.proof_lut_n   = engine_.proof_n();
            snap.vp.proof_key     = engine_.proof_key();
        }

        // Blank-white view (+0x1330, BlankWhiteView): CSP shows a plain white canvas, so the presenter
        // fills the canvas area white through the same ViewMap; no scene, no composite.
        if (snap.blank_white) {
            const int32_t bw_lod = std::clamp<int32_t>(snap.cur_mip, 0, static_cast<int32_t>(gp::kMaxLod));
            gp::SessionEffects beff{};
            session_ = gp::reduce_session(session_, session_.phase == gp::SessionPhase::Armed
                                                    ? gp::SessionEvent::FirstFrameReady : gp::SessionEvent::FrameRendered, beff);
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            first_frame_recorded_ = true;
            invalidate_same_frame_reuse();
            stats.frames_rendered.fetch_add(1, std::memory_order_relaxed);
            stats.gp_blank_white_frames.fetch_add(1, std::memory_order_relaxed);
            const uint64_t bnow = GetTickCount64();
            last_active_ms_.store(bnow, std::memory_order_relaxed);
            interactive_mode_.store(static_cast<uint32_t>(req_mode), std::memory_order_relaxed);
            if (req_mode >= InteractiveMode::Scrub) interactive_last_ms_.store(bnow, std::memory_order_relaxed);
            out_vp_params                     = snap.vp;
            out_vp_params.mip_scale           = 1.0;
            out_vp_params.lvl0_w              = std::max<int32_t>(1, (snap.canvas_w + (1 << bw_lod) - 1) >> bw_lod);
            out_vp_params.lvl0_h              = std::max<int32_t>(1, (snap.canvas_h + (1 << bw_lod) - 1) >> bw_lod);
            out_vp_params.external_canvas_srv = nullptr;
            out_vp_params.ext_w               = 0;
            out_vp_params.ext_h               = 0;
            out_vp_params.blank_white         = true;
            out_vp_params.content_gen         = content_gen;
            out_vp_params.tile_seq            = tile_write_seq;
            out_vp_params.is_playback_lease   = !full_window_flip_on;
            out_vp_params.active              = true;
            clear_pending_settle_latch(/*count_cancel=*/false);
            pending_settle_from_fallback_ = false;
            last_scope_rc_ = D3D11FlipRect{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
            return PaintVerdict::BypassCpuPaint;
        }

        static const int64_t s_freq = []() noexcept {
            LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        auto qpc_now = []() noexcept -> int64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return q.QuadPart;
        };
        auto to_us = [&](int64_t d) noexcept -> uint64_t {
            return (d > 0) ? static_cast<uint64_t>((d * 1000000LL) / s_freq) : 0ULL;
        };

        // P1-15: composite at CSP's view mip, capped to the scene's deepest native mip + 1 (cached per doc
        // from the last scene build; refreshed below once this frame's scene is built).
        // During active Scrub on scenes with heavy full-canvas always-ensure lazy (3D) layers, step down
        // from LOD 0 -> LOD 1 for instant ~5ms scrubbing, settling cleanly to full LOD 0 on pause.
        const uint8_t view_mip = static_cast<uint8_t>(std::clamp<int32_t>(snap.cur_mip, 0, static_cast<int32_t>(gp::kMaxLod)));
        const uint8_t known_max_mip = (doc_max_mip_doc_ == doc_id) ? doc_max_mip_ : view_mip;
        uint8_t lod_k = (doc_max_mip_doc_ == doc_id) ? gp::cap_composite_lod(view_mip, doc_max_mip_) : view_mip;
        const bool known_heavy_lazy = (doc_has_heavy_lazy_doc_ == doc_id) && doc_has_heavy_lazy_;
        lod_k = compute_scrub_preview_lod(req_mode == InteractiveMode::Scrub, lod_k, known_max_mip, known_heavy_lazy,
                                          scrub_in_motion);
        int32_t lod_w = 0, lod_h = 0;
        double  lod_mip_scale = 1.0;
        gp::ViewWindow win{};
        compute_view_window(snap, view_mip, lod_k, lod_w, lod_h, lod_mip_scale, win);

        // Phase 2A / 3: Exact & Subset Same-Frame Zero-Work Reuse (<10 us on duplicate WM_PAINTs & Pan/Zoom/Rotate!)
        if (session_.phase == gp::SessionPhase::Playing && last_rendered_srv_ != nullptr) {
            uint32_t rmiss = 0u;
            if (content_gen == 0ULL || content_gen != last_rendered_content_gen_) rmiss |= (1u << 0);
            if (tile_write_seq != last_rendered_tile_seq_)                        rmiss |= (1u << 1);
            if (doc_id != last_rendered_doc_id_)                                  rmiss |= (1u << 2);
            if (snap.canvas_w != last_rendered_cw_ || snap.canvas_h != last_rendered_ch_) rmiss |= (1u << 3);
            if (snap.hide_draft != last_rendered_hide_draft_)                     rmiss |= (1u << 4);
            if (!last_rendered_win_.contains(win))                                rmiss |= (1u << 5);
            if (!can_reuse_inexact_frame_for_pan(
                    pan_input_active || req_mode == InteractiveMode::PanZoom,
                    last_rendered_exact_,
                    last_rendered_pan_reusable_,
                    last_rendered_final_))                                        rmiss |= (1u << 6);
            if (!engine_.is_ready() || engine_.device_gen() != last_rendered_dev_gen_) rmiss |= (1u << 7);
            if (pre_job_.prepared)                                                rmiss |= (1u << 8);
            if (want_parity_dump_.load(std::memory_order_relaxed))                rmiss |= (1u << 9);
            rmiss |= gp::colorize_reuse_miss(last_rendered_colorize_h_, latest_colorize_h_); // bit 10 (PR 1D)
            rmiss |= gp::adjust_reuse_miss(last_rendered_adjust_h_, latest_adjust_h_);       // bit 11 (PR 2A)
            // PR 2A I-LUT-EXACT-INVAL: a reused frame is never rebuilt, so re-probe every correction layer's
            // full ramp (no pre-plan is in flight here: bit 8 would be set).
            if (rmiss == 0u && last_adjust_scene_.adjust_count > 0u && !recheck_adjust_for(last_adjust_scene_)) {
                rmiss |= gp::kReuseMissAdjust;
            }
            if (rmiss == 0u) {
                stats.same_frame_reuses.fetch_add(1, std::memory_order_relaxed);
                if (!last_rendered_exact_ && last_rendered_final_) stats.gp_final_reuses.fetch_add(1, std::memory_order_relaxed);
                if (win != last_rendered_win_) {
                    stats.subset_reuses.fetch_add(1, std::memory_order_relaxed);
                }
                stats.frames_rendered.fetch_add(1, std::memory_order_relaxed);
                if (req_mode == InteractiveMode::Scrub)          stats.interactive_scrub_frames.fetch_add(1, std::memory_order_relaxed);
                else if (req_mode == InteractiveMode::PanZoom)   stats.interactive_pan_frames.fetch_add(1, std::memory_order_relaxed);
                else if (req_mode == InteractiveMode::LiveBrush) stats.interactive_brush_frames.fetch_add(1, std::memory_order_relaxed);
                const uint64_t now_ms = GetTickCount64();
                last_active_ms_.store(now_ms, std::memory_order_relaxed);
                interactive_mode_.store(static_cast<uint32_t>(req_mode), std::memory_order_relaxed);
                const bool vp_moved_reuse = has_vp_transform_moved(
                    has_last_presented_m6_,
                    last_presented_m6_, last_presented_org_x_, last_presented_org_y_,
                    last_presented_bias_x_, last_presented_bias_y_,
                    snap.vp.matrix6, snap.vp.origin_x, snap.vp.origin_y,
                    snap.vp.view_bias_x, snap.vp.view_bias_y);
                std::memcpy(last_presented_m6_, snap.vp.matrix6, sizeof(last_presented_m6_));
                last_presented_org_x_  = snap.vp.origin_x;
                last_presented_org_y_  = snap.vp.origin_y;
                last_presented_bias_x_ = snap.vp.view_bias_x;
                last_presented_bias_y_ = snap.vp.view_bias_y;
                has_last_presented_m6_ = true;
                // Static cursor-hover WM_PAINTs during Scrub/PanZoom grace must NOT extend interactive_last_ms_!
                if (req_mode == InteractiveMode::LiveBrush ||
                    (req_mode == InteractiveMode::PanZoom && vp_moved_reuse)) {
                    interactive_last_ms_.store(now_ms, std::memory_order_relaxed);
                }
                out_vp_params                     = snap.vp;
                out_vp_params.content_gen         = content_gen;
                out_vp_params.tile_seq            = tile_write_seq;
                out_vp_params.mip_scale           = lod_mip_scale;
                out_vp_params.lvl0_w              = lod_w;  // canvas extent at the composite LOD
                out_vp_params.lvl0_h              = lod_h;
                out_vp_params.external_canvas_srv = last_rendered_srv_;
                out_vp_params.ext_w               = last_rendered_w_;
                out_vp_params.ext_h               = last_rendered_h_;
                // Subset Reuse samples the texture rendered with last_rendered_win_'s FrameWindow origin.
                out_vp_params.ext_org_x           = last_rendered_org_x_;
                out_vp_params.ext_org_y           = last_rendered_org_y_;
                out_vp_params.render_seq          = last_rendered_seq_;   // same pixels as the last render
                out_vp_params.is_playback_lease   = !full_window_flip_on;
                out_vp_params.active              = true;
                clear_pending_settle_latch(/*count_cancel=*/false);
                pending_settle_from_fallback_ = false;
                last_scope_rc_ = D3D11FlipRect{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
                return PaintVerdict::BypassCpuPaint;
            }
            stats.reuse_miss_mask.fetch_or(rmiss, std::memory_order_relaxed);
        }

        // Wait for any in-flight background pre-plan job before touching engine_/PagePool!
        wait_preplan_done();
        apply_pose_config_ui();   // E82 pose cache: settings / salt / arm (pool is quiet here)
        fill_pose_ctx(req_mode == InteractiveMode::Playback, win, content_gen, tile_write_seq);
        last_frame_mat_deferred_ = 0u; // PR 4: refreshed by materialize_lazy_for_paint (0 = clean frame)
        last_frame_mat_us_       = 0u;

        const int64_t t0 = qpc_now();
        int64_t t_scene = t0;
        const uint32_t deadline_ms = !first_frame_recorded_ ? first_frame_ms_cfg_ : 35u;
        gp::CompileOptions copt{};
        copt.enable_memo      = true;
        copt.enable_occlusion = true;
        copt.enable_root_skip = true;
        copt.premul_output    = true;
        copt.policy_hash      = scene_reader_.policy().policy_hash();

        const uint32_t phys = detect_physical_core_count();
        const uint32_t n_threads = std::max<uint32_t>(1u, std::min<uint32_t>(max_threads, phys));
        auto mt_for = [&](size_t count, auto&& fn) {
            if (count <= 1u || n_threads <= 1u) {
                for (size_t i = 0u; i < count; ++i) fn(i);
                return;
            }
            struct DispatchBox { decltype(&fn) fn_ptr; } box{ &fn };
            pool.dispatch(
                static_cast<int32_t>(count),
                [](void* p, int32_t idx) { (*reinterpret_cast<DispatchBox*>(p)->fn_ptr)(static_cast<size_t>(idx)); },
                &box, n_threads
            );
        };

        // PR 2A I-LUT-EXACT-INVAL: the pre-planned scene's LUTs must still match CSP's kernels right now.
        const bool pre_adjust_ok = !(pre_job_.prepared && pre_job_.cpu_done && pre_scene_.adjust_count > 0u) ||
                                   recheck_adjust_for(pre_scene_);
        const bool preplan_match =
            pre_job_.prepared && pre_job_.cpu_done && pre_adjust_ok &&
            content_gen != 0ULL &&
            pre_content_gen_ == content_gen &&
            pre_tile_seq_ == tile_write_seq &&
            pre_doc_id_ == doc_id &&
            snap.hide_draft == last_rendered_hide_draft_ &&
            pre_job_.full_win == win &&
            !pre_job_.has_stale &&            // I-UI-ORDER: Stale lazy tile -> materialize() first
            gp::colorize_preplan_ok(pre_colorize_h_, latest_colorize_h_) && // I-KEY-COMPLETE (PR 1D)
            gp::adjust_preplan_ok(pre_adjust_h_, latest_adjust_h_) &&       // I-KEY-COMPLETE (PR 2A)
            pre_pose_sig_ == pose_ctx_sig() &&                              // E82 pose cache: same pose keys
            !win.empty() &&
            !want_parity_dump_.load(std::memory_order_relaxed);

        gp::FrameResult fres{};
        const uint64_t pool_exh_before = engine_.pool_exhausted_frames();
        const uint64_t memo_exh_before = engine_.memo_exhausted_frames();
        const gp::FrameScene*   active_scene    = &scene_scratch_;
        const gp::SurfaceTable* active_surfaces = &surf_scratch_;

        if (preplan_match) {
            stats.async_preplan_hits.fetch_add(1, std::memory_order_relaxed);
            note_pose_frame(pre_scene_, pre_surfaces_, win, /*missed=*/false, 0u, 0u); // E82 pose cache: hit frame
            stats.last_layers_total.store(pre_layers_tot_, std::memory_order_relaxed);
            stats.last_layers_visible.store(pre_layers_vis_, std::memory_order_relaxed);
            stats.last_reject_mask.store(0u, std::memory_order_relaxed);
            active_scene    = &pre_scene_;
            active_surfaces = &pre_surfaces_;
            t_scene = qpc_now();
            fres = engine_.finish_preplanned_render(
                pre_job_, pre_scene_, pre_surfaces_, tile_src_,
                deadline_ms, /*generate_mips=*/true, mt_for
            );
            if (!fres.ok) {
                if (fres.device_lost || engine_.device_lost()) {
                    presenter.handle_device_lost_hr(engine_.last_device_lost_hr());
                }
                fallback_to_stock(doc_id, presenter);
                return PaintVerdict::FallbackStock;
            }
            if (fres.stats.read_failures > 0u) {
                stats.gp_tile_read_failures.fetch_add(fres.stats.read_failures, std::memory_order_relaxed);
            }
            if (should_fallback_on_armed_read_failure(session_.phase == gp::SessionPhase::Armed, fres.stats.read_failures)) {
                fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
                return PaintVerdict::FallbackStock;
            }
        } else {
            if (pre_job_.prepared) {
                engine_.cancel_preplan(pre_job_);
            }
            update_mask_materializer(snap.layer_ren);
            uint32_t l_tot = 0u, l_vis = 0u;
            uint64_t surf_hits = 0ULL;
            const bool eligible = scene_reader_.build_scene(
                snap.canvas_model, snap.root_layer, snap.layer_ren,
                snap.canvas_w, snap.canvas_h, snap.hide_draft,
                /*census_all_cels=*/false,
                scene_scratch_, surf_scratch_, l_tot, l_vis,
                tile_write_seq, &surf_hits, content_gen
            );
            if (surf_hits > 0ULL) stats.surface_cache_hits.fetch_add(surf_hits, std::memory_order_relaxed);
            if (const uint32_t ls = scene_reader_.last_leaf_skips(); ls > 0u) {
                stats.gp_leaf_skips.fetch_add(ls, std::memory_order_relaxed);
            }
            t_scene = qpc_now();

            stats.last_layers_total.store(l_tot, std::memory_order_relaxed);
            stats.last_layers_visible.store(l_vis, std::memory_order_relaxed);
            stats.last_reject_mask.store(scene_scratch_.ineligible.feature_mask, std::memory_order_relaxed);
            note_lowering_telemetry(scene_scratch_);

            if (!eligible) {
                log_rejection_once("paint", scene_scratch_.ineligible, l_vis, l_tot);
                fallback_to_stock(doc_id, presenter, is_playback_req, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
                return PaintVerdict::FallbackStock;
            }
            update_doc_te_bloom(doc_id, surf_scratch_);
            latest_colorize_h_ = scene_scratch_.colorize_hash; // PR 1D (I-KEY-COMPLETE)
            doc_max_mip_doc_ = doc_id;
            doc_max_mip_     = scene_scratch_.max_csp_mip;
            bool scene_heavy_lazy = false;
            const bool large_canvas = static_cast<int64_t>(snap.canvas_w) * static_cast<int64_t>(snap.canvas_h) >= 1000000LL;
            for (const gp::LazyLayerRef& lz : scene_scratch_.lazy) {
                const gp::SurfaceDesc* sd = surf_scratch_.get(lz.color);
                if (sd && (sd->lazy_flags & gp::kLazyAlwaysEnsure) != 0u &&
                    (sd->lazy_flags & gp::kLazyFullCanvas) != 0u &&
                    large_canvas) {
                    scene_heavy_lazy = true;
                    break;
                }
            }
            doc_has_heavy_lazy_doc_ = doc_id;
            doc_has_heavy_lazy_     = scene_heavy_lazy;
            const uint8_t capped = compute_scrub_preview_lod(
                req_mode == InteractiveMode::Scrub,
                gp::cap_composite_lod(view_mip, doc_max_mip_),
                doc_max_mip_,
                scene_heavy_lazy,
                scrub_in_motion);
            if (capped != lod_k) {
                lod_k = capped;
                compute_view_window(snap, view_mip, lod_k, lod_w, lod_h, lod_mip_scale, win);
                // E82 canonical 3D / pose admission depend on the composite LOD and window: rebuild with the final one
                // (first frame of a document only).
                if (!scene_scratch_.canon.empty() || scene_reader_.pose_build_stats().layers != 0u ||
                    scene_reader_.pose_build_stats().no_room != 0u) {
                    fill_pose_ctx(req_mode == InteractiveMode::Playback, win, content_gen, tile_write_seq);
                    uint32_t l_tot2 = 0u, l_vis2 = 0u;
                    if (!scene_reader_.build_scene(snap.canvas_model, snap.root_layer, snap.layer_ren,
                                                   snap.canvas_w, snap.canvas_h, snap.hide_draft, /*census_all_cels=*/false,
                                                   scene_scratch_, surf_scratch_, l_tot2, l_vis2, tile_write_seq, nullptr, content_gen)) {
                        log_rejection_once("paint", scene_scratch_.ineligible, l_vis2, l_tot2);
                        fallback_to_stock(doc_id, presenter, is_playback_req, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
                        return PaintVerdict::FallbackStock;
                    }
                }
            }

            if (!win.empty() && !scene_scratch_.lazy.empty()) {
                // PR 1C (I-UI-ORDER): between wait_preplan_done() above and the next kick_async_preplan().
                bool latch_doc = true;
                if (!materialize_lazy_for_paint(snap, win, content_gen, tile_write_seq, req_mode, pan_input_active, &latch_doc)) {
                    fallback_to_stock(doc_id, presenter, latch_doc);
                    return PaintVerdict::FallbackStock;
                }
            }
            if (!win.empty() && !scene_scratch_.proxy_fx.empty()) {
                // PR 3B (I-UI-ORDER): PagePool-first ProxyFx; a still-missing effect tile makes this paint Stock
                // (never a hole). A budget deferral never latches the document off E82; a permanent refusal does.
                bool latch = true;
                if (!materialize_proxy_fx_for_paint(snap, win, req_mode, latch)) {
                    stats.gp_proxy_fx_reject_last.store(static_cast<uint32_t>(scene_reader_.last_fx_reject()), std::memory_order_relaxed);
                    fallback_to_stock(doc_id, presenter, latch);
                    return PaintVerdict::FallbackStock;
                }
            }
            // PR 2A (I-UI-ORDER): bake / recheck correction LUTs after the final scene rebuild, before render.
            if (!resolve_adjust_for(scene_scratch_)) {
                stats.last_reject_mask.store(scene_scratch_.ineligible.feature_mask, std::memory_order_relaxed);
                fallback_to_stock(doc_id, presenter, is_playback_req, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
                return PaintVerdict::FallbackStock;
            }
            latest_adjust_h_ = scene_scratch_.adjust_hash;
            if (!win.empty()) {
                fres = engine_.render(
                    scene_scratch_, surf_scratch_, win, tile_src_,
                    deadline_ms, copt, /*generate_mips=*/true, mt_for
                );
                if (!fres.ok) {
                    if (fres.device_lost || engine_.device_lost()) {
                        presenter.handle_device_lost_hr(engine_.last_device_lost_hr());
                    }
                    fallback_to_stock(doc_id, presenter);
                    return PaintVerdict::FallbackStock;
                }
                if (fres.stats.read_failures > 0u) {
                    stats.gp_tile_read_failures.fetch_add(fres.stats.read_failures, std::memory_order_relaxed);
                }
                if (should_fallback_on_armed_read_failure(session_.phase == gp::SessionPhase::Armed, fres.stats.read_failures)) {
                    fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
                    return PaintVerdict::FallbackStock;
                }
                // PR 4 (I-UI-ORDER): still between wait_preplan_done() and the next kick_async_preplan(); every
                // handle in scene_scratch_ came from this paint's build_scene.
                maybe_materialize_ahead(scene_scratch_, win);
            } else {
                fres.ok = true;
            }
        }

        // Complete frames only. A frame with a tile that is missing, coarser or from another cel is finished now, with a
        // longer deadline, and if that fails the CPU draws this paint; the overlay keeps the last complete frame up
        // meanwhile. A late frame is a hitch, a mixed one is a visible glitch.
        if (complete_frames_cfg_ && !win.empty() && !snap.vp.all_surround && !snap.vp.blank_white && !fres.exact) {
            stats.gp_incomplete_frames.fetch_add(1, std::memory_order_relaxed);
            const bool own_scene = (active_scene == &scene_scratch_);
            bool usable = true;
            const uint64_t fin_t0 = GetTickCount64();
            const auto fin_left_ms = [&]() noexcept -> uint32_t { // one deadline for all passes together
                const uint64_t used = GetTickCount64() - fin_t0;
                return used >= kFinishBudgetMs ? 0u : static_cast<uint32_t>(kFinishBudgetMs - used);
            };
            for (uint32_t pass = 0u; usable && pass < kFinishPasses && !fres.exact; ++pass) {
                if (pass != 0u && (fin_left_ms() < 5u || (fres.stats.tiles_uploaded == 0u && fres.stats.tiles_dispatched == 0u &&
                                                          fres.stats.resample_jobs == 0u && last_frame_mat_deferred_ == 0u))) {
                    break; // out of time, or the last pass changed nothing
                }
                if (own_scene && (!scene_scratch_.lazy.empty() || !scene_scratch_.proxy_fx.empty()) &&
                    (fres.has_stale || fres.has_missing_content || last_frame_mat_deferred_ != 0u)) {
                    if (!scene_scratch_.lazy.empty()) {
                        bool latch_doc = false;
                        mat_budget_override_ms_ = std::max<uint32_t>(fin_left_ms(), 1u);
                        usable = materialize_lazy_for_paint(snap, win, content_gen, tile_write_seq, req_mode, pan_input_active, &latch_doc);
                        mat_budget_override_ms_ = 0u;
                    }
                    if (usable && !scene_scratch_.proxy_fx.empty()) {
                        bool latch_fx = false;
                        usable = materialize_proxy_fx_for_paint(snap, win, req_mode, latch_fx);
                    }
                    usable = usable && resolve_adjust_for(scene_scratch_);
                    if (!usable) break;
                    latest_adjust_h_ = scene_scratch_.adjust_hash;
                }
                fres = engine_.render(*active_scene, *active_surfaces, win, tile_src_, std::max<uint32_t>(fin_left_ms(), 1u), copt,
                                      /*generate_mips=*/true, mt_for);
                if (!fres.ok && (fres.device_lost || engine_.device_lost())) {
                    presenter.handle_device_lost_hr(engine_.last_device_lost_hr());
                }
                usable = fres.ok;
            }
            if (!usable || !fres.exact) {
                stats.gp_incomplete_fallbacks.fetch_add(1, std::memory_order_relaxed);
                stats.gp_incomplete_last.store((fres.has_stale ? 1u : 0u) | (fres.has_missing_content ? 2u : 0u) |
                                               (fres.stats.read_failures != 0u ? 4u : 0u) | (last_frame_mat_deferred_ != 0u ? 8u : 0u) |
                                               (usable ? 0u : 16u), std::memory_order_relaxed);
                // Several in a row: this scene cannot be completed right now, stop trying for a while. A single one only
                // costs this paint, also during playback, where CSP skipped its own pre-render because of us.
                note_streak_doc(doc_id);
                const bool give_up = (++incomplete_streak_ >= kIncompleteGiveUp);
                fallback_to_stock(doc_id, presenter, false, this_paint_covers_scope,
                                  snap.vp.window_off, out_expect_settle_blit);
                if (give_up) latch_fallback(doc_id, /*hitched=*/true);
                return PaintVerdict::FallbackStock;
            }
            stats.gp_incomplete_finished.fetch_add(1, std::memory_order_relaxed);
        }
        incomplete_streak_ = 0u;

        // Presentable-surface invariant: NEVER return BypassCpuPaint when try_present_playback_lease()
        // would have no valid canvas SRV (and isn't all_surround / blank_white), otherwise CSP skips
        // repainting window_off while overlays accumulate onto stale backing pixels!
        if (!snap.vp.all_surround && !snap.vp.blank_white && fres.canvas_srv == nullptr) {
            fallback_to_stock(doc_id, presenter, is_playback_req, this_paint_covers_scope, snap.vp.window_off, out_expect_settle_blit);
            return PaintVerdict::FallbackStock;
        }

        const int64_t t_end = qpc_now();

        // Optional on-demand straight-alpha parity BMP dump (finish streaming ALL visible tiles via MT pool first!)
        if (want_parity_dump_.exchange(false, std::memory_order_acq_rel) && !win.empty()) {
            gp::CompileOptions straight_opt = copt;
            straight_opt.premul_output    = false;
            straight_opt.enable_root_skip = false;
            gp::FrameResult sres{};
            for (int attempt = 0; attempt < 3; ++attempt) {
                sres = engine_.render(
                    *active_scene, *active_surfaces, win, tile_src_,
                    5000u, straight_opt, /*generate_mips=*/false, mt_for
                );
                if (!sres.ok || sres.exact) break;
            }
            if (sres.ok) {
                std::vector<uint32_t> bgra;
                int32_t rw = 0, rh = 0;
                if (engine_.readback_frame_bgra(bgra, rw, rh)) {
                    save_parity_bmp_and_hash(bgra, rw, rh);
                }
                fres = engine_.render(
                    *active_scene, *active_surfaces, win, tile_src_,
                    100u, copt, /*generate_mips=*/true, mt_for
                );
            }
        }

        gp::SessionEffects eff{};
        if (session_.phase == gp::SessionPhase::Armed) {
            session_ = gp::reduce_session(session_, gp::SessionEvent::FirstFrameReady, eff);
        } else {
            session_ = gp::reduce_session(session_, gp::SessionEvent::FrameRendered, eff);
        }
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);

        if (!first_frame_recorded_) {
            first_frame_recorded_ = true;
            const uint64_t ps_q = play_start_qpc_.load(std::memory_order_acquire);
            if (ps_q > 0ULL && static_cast<uint64_t>(t_end) > ps_q) {
                stats.last_ttff_us.store(to_us(t_end - static_cast<int64_t>(ps_q)), std::memory_order_relaxed);
            }
        }

        const auto pstats = engine_.pool_stats();
        stats.frames_rendered.fetch_add(1, std::memory_order_relaxed);
        if (req_mode == InteractiveMode::Scrub)          stats.interactive_scrub_frames.fetch_add(1, std::memory_order_relaxed);
        else if (req_mode == InteractiveMode::PanZoom)   stats.interactive_pan_frames.fetch_add(1, std::memory_order_relaxed);
        else if (req_mode == InteractiveMode::LiveBrush) stats.interactive_brush_frames.fetch_add(1, std::memory_order_relaxed);
        stats.tiles_dispatched.fetch_add(fres.stats.tiles_dispatched, std::memory_order_relaxed);
        stats.tiles_skipped.fetch_add(fres.stats.tiles_skipped, std::memory_order_relaxed);
        stats.tiles_uploaded.fetch_add(fres.stats.tiles_uploaded, std::memory_order_relaxed);
        stats.tiles_deferred.fetch_add(fres.stats.tiles_deferred, std::memory_order_relaxed);
        stats.prefix_memo_hits.fetch_add(fres.stats.prefix_memo_hits, std::memory_order_relaxed);
        stats.folder_memo_hits.fetch_add(fres.stats.folder_memo_hits, std::memory_order_relaxed);
        stats.occluded_ops.fetch_add(fres.stats.occluded_ops, std::memory_order_relaxed);
        stats.resample_jobs.fetch_add(fres.stats.resample_jobs, std::memory_order_relaxed);
        const uint64_t sc_us  = to_us(t_scene - t0);
        const uint64_t tot_us = to_us(t_end - t0);
        stats.last_scene_us.store(sc_us, std::memory_order_relaxed);
        stats.last_plan_us.store(fres.stats.plan_us, std::memory_order_relaxed);
        stats.last_upload_us.store(fres.stats.upload_us, std::memory_order_relaxed);
        stats.last_dispatch_us.store(fres.stats.dispatch_us, std::memory_order_relaxed);
        stats.last_total_us.store(tot_us, std::memory_order_relaxed);
        publish_cpu_opt_telemetry();
        const uint32_t sidx = stats.session_frame_count.fetch_add(1u, std::memory_order_relaxed);
        if (sidx < GpuPlaybackTelemetry::kMaxSessionFrames) {
            stats.session_total_us[sidx]    = static_cast<uint32_t>(std::min<uint64_t>(tot_us, 0xFFFFFFFFULL));
            stats.session_scene_us[sidx]    = static_cast<uint32_t>(std::min<uint64_t>(sc_us, 0xFFFFFFFFULL));
            stats.session_plan_us[sidx]     = static_cast<uint32_t>(std::min<uint64_t>(fres.stats.plan_us, 0xFFFFFFFFULL));
            stats.session_upload_us[sidx]   = static_cast<uint32_t>(std::min<uint64_t>(fres.stats.upload_us, 0xFFFFFFFFULL));
            stats.session_dispatch_us[sidx] = static_cast<uint32_t>(std::min<uint64_t>(fres.stats.dispatch_us, 0xFFFFFFFFULL));
        }
        stats.vram_bytes.store(pstats.vram_bytes_allocated, std::memory_order_relaxed);
        stats.last_lod.store(static_cast<uint32_t>(lod_k), std::memory_order_relaxed);
        stats.gp_lod_capped.store((view_mip > lod_k) ? static_cast<uint32_t>(view_mip - lod_k) : 0u, std::memory_order_relaxed);
        if (lod_k > view_mip) stats.gp_scrub_preview_lod_frames.fetch_add(1, std::memory_order_relaxed);
        last_rendered_seq_ = ++render_seq_counter_;   // fresh pixels behind the canvas SRV (Same-Frame Reuse keeps it)
        // Motion-gated scrub LOD: a preview (coarser than the view mip) or partially materialized Scrub frame is
        // refined to LOD 0 once the scrub stops moving (maybe_refine_paused_scrub re-invalidates the canvas).
        if (req_mode == InteractiveMode::Scrub) {
            const bool preview = (lod_k > view_mip) || (last_frame_mat_deferred_ != 0u) || (fres.stats.tiles_deferred != 0u);
            scrub_refine_pending_ = preview;
            if (!preview) scrub_refine_attempts_ = 0u;
        } else {
            scrub_refine_pending_ = false;
            scrub_refine_attempts_ = 0u;
        }
        if (snap.dpi_scale != 1.0) stats.gp_hidpi_frames.fetch_add(1, std::memory_order_relaxed);
        if (snap.canvas_w > 8192 || snap.canvas_h > 8192) stats.gp_large_canvas_frames.fetch_add(1, std::memory_order_relaxed);
        note_vram_telemetry();
        stats.last_frame_ops.store(fres.stats.total_ops, std::memory_order_relaxed);
        const uint64_t now_act_ms = GetTickCount64();
        last_active_ms_.store(now_act_ms, std::memory_order_relaxed);
        interactive_mode_.store(static_cast<uint32_t>(req_mode), std::memory_order_relaxed);
        {
            // Deferred-tile convergence: re-invalidate a held-still PanZoom / Scrub frame that is still streaming.
            const bool conv_moved = has_vp_transform_moved(
                has_last_presented_m6_,
                last_presented_m6_, last_presented_org_x_, last_presented_org_y_,
                last_presented_bias_x_, last_presented_bias_y_,
                snap.vp.matrix6, snap.vp.origin_x, snap.vp.origin_y,
                snap.vp.view_bias_x, snap.vp.view_bias_y);
            const bool conv_changed = conv_moved || content_gen != last_rendered_content_gen_ ||
                                      doc_id != last_rendered_doc_id_ || !(win == last_rendered_win_);
            const bool conv_mode = session_.phase == gp::SessionPhase::Playing &&
                                   (req_mode == InteractiveMode::PanZoom || req_mode == InteractiveMode::Scrub);
            const bool was_capped = converge_.capped;
            if (should_request_deferred_convergence(
                    converge_, conv_mode, conv_changed,
                    fres.exact && fres.canvas_srv != nullptr, fres.has_missing_content, last_frame_mat_deferred_,
                    engine_.pool_exhausted_frames() != pool_exh_before,
                    engine_.memo_exhausted_frames() != memo_exh_before,
                    now_act_ms)) {
                HWND h = presenter.active_hwnd();
                const D3D11FlipRect sc{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
                if (h && IsWindow(h)) {
                    invalidate_canvas_window(h, sc);
                    stats.gp_converge_posts.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (converge_.capped && !was_capped) stats.gp_converge_capped.fetch_add(1, std::memory_order_relaxed);
        }
        std::memcpy(last_presented_m6_, snap.vp.matrix6, sizeof(last_presented_m6_));
        last_presented_org_x_  = snap.vp.origin_x;
        last_presented_org_y_  = snap.vp.origin_y;
        last_presented_bias_x_ = snap.vp.view_bias_x;
        last_presented_bias_y_ = snap.vp.view_bias_y;
        has_last_presented_m6_ = true;
        if (req_mode >= InteractiveMode::Scrub) {
            interactive_last_ms_.store(now_act_ms, std::memory_order_relaxed);
        }

        out_vp_params                     = snap.vp;
        out_vp_params.mip_scale           = lod_mip_scale;
        out_vp_params.lvl0_w              = lod_w;  // canvas extent (ViewMap bound), never the texture size
        out_vp_params.lvl0_h              = lod_h;
        out_vp_params.external_canvas_srv = fres.canvas_srv;
        out_vp_params.ext_w               = fres.w; // FrameWindow allocation (UV normalization)
        out_vp_params.ext_h               = fres.h;
        out_vp_params.ext_org_x           = fres.org_x;
        out_vp_params.ext_org_y           = fres.org_y;
        out_vp_params.render_seq          = last_rendered_seq_;
        out_vp_params.content_gen         = content_gen;
        out_vp_params.tile_seq            = tile_write_seq;
        out_vp_params.is_playback_lease   = !full_window_flip_on;
        out_vp_params.active              = true;

        // Snapshot rendered frame identity for Same-Frame Zero-Work Reuse + next Async Pre-Plan
        last_rendered_doc_id_      = doc_id;
        last_rendered_content_gen_ = content_gen;
        last_rendered_colorize_h_  = active_scene->colorize_hash;
        last_rendered_adjust_h_    = active_scene->adjust_hash;
        if (snap.vp.proof_lut_srv) stats.gp_proof_frames.fetch_add(1, std::memory_order_relaxed);
        snapshot_adjust_layers(*active_scene);
        if (active_scene->adjust_count > 0u) stats.gp_lut_frames.fetch_add(1, std::memory_order_relaxed);
        stats.gp_lut_uploads.store(engine_.lut_uploads(), std::memory_order_relaxed);
        last_rendered_tile_seq_    = tile_write_seq;
        last_rendered_dev_gen_     = engine_.device_gen();
        last_rendered_cw_          = snap.canvas_w;
        last_rendered_ch_          = snap.canvas_h;
        last_rendered_hide_draft_  = snap.hide_draft;
        last_rendered_win_         = win;
        last_rendered_srv_         = fres.canvas_srv;
        last_rendered_w_           = fres.w;
        last_rendered_h_           = fres.h;
        last_rendered_org_x_       = fres.org_x;
        last_rendered_org_y_       = fres.org_y;
        last_rendered_exact_        = fres.exact && (fres.canvas_srv != nullptr);
        last_rendered_pan_reusable_ = (fres.canvas_srv != nullptr) && !fres.has_missing_content;
        {
            // E82 Pillar 3 (Section 5.3): a frame whose only Stale tiles are pose tiles CSP already rendered for this
            // (content_gen, tile_write_seq) cannot improve: a duplicate WM_PAINT may reuse it.
            const std::vector<gp::MaterializeReq>& notes = engine_.last_stale_notes();
            bool all_pose_ensured = true;
            for (const gp::MaterializeReq& r : notes) {
                const gp::SurfaceDesc* nsd = active_surfaces->get(r.sid);
                if (!nsd || !nsd->is_pose_keyed() || !tile_src_.is_ensured(nsd->stable_key, r.lod.k, r.tile)) {
                    all_pose_ensured = false;
                    break;
                }
            }
            last_rendered_final_ = (fres.canvas_srv != nullptr) &&
                compute_last_rendered_final(last_rendered_exact_, fres.has_missing_content, engine_.last_stream_wants(),
                                            last_frame_mat_deferred_, notes.size(), all_pose_ensured);
        }

        last_scope_rc_ = D3D11FlipRect{ snap.vp.clip_x0, snap.vp.clip_y0, snap.vp.clip_x1, snap.vp.clip_y1 };
        clear_pending_settle_latch(/*count_cancel=*/false);
        pending_settle_from_fallback_ = false;
        return PaintVerdict::BypassCpuPaint;
    }

    bool would_cover_settle_blit(
        HWND                      blit_hwnd,
        const void*               offscreen,
        bool                      has_blit_rc,
        const RECT&               blit_rc,
        const D3D11FlipPresenter& presenter
    ) const noexcept {
        if (presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) return false;
        const D3D11FlipRect sc = active_settle_scope(presenter);
        return is_e82_covering_settle_blit(blit_hwnd, presenter.active_hwnd(), offscreen, expected_settle_off_, has_blit_rc, blit_rc, sc);
    }

    bool in_timeout_redraw() const noexcept { return in_timeout_redraw_; }

    void on_screen_blit_done(
        bool&               io_expect_settle_blit,
        HWND                blit_hwnd,
        const void*         offscreen,
        bool                has_blit_rc,
        const RECT&         blit_rc,
        D3D11FlipPresenter& presenter,
        bool                stale_pre_gesture_pixels = false,
        uint32_t            paint_rend_us = 1u,
        bool                has_gpu_settle_sample = true
    ) noexcept {
        if (presenter.attach_owner() != D3D11FlipPresenter::AttachOwner::PlaybackLease) {
            io_expect_settle_blit = false;
            return;
        }
        const D3D11FlipRect sc = active_settle_scope(presenter);
        if (in_timeout_redraw_) {
            if (is_e82_covering_settle_blit(blit_hwnd, presenter.active_hwnd(), offscreen, expected_settle_off_, has_blit_rc, blit_rc, sc)) {
                timeout_redraw_saw_blit_ = true;
            }
            return;
        }
        if (io_expect_settle_blit) {
            if (is_e82_covering_settle_blit(blit_hwnd, presenter.active_hwnd(), offscreen, expected_settle_off_, has_blit_rc, blit_rc, sc)) {
                const uint64_t now_ms  = GetTickCount64();
                const uint64_t elapsed = (stop_stamp_ms_ > 0ULL && now_ms >= stop_stamp_ms_) ? (now_ms - stop_stamp_ms_) : 0ULL;
                if (stale_pre_gesture_pixels && elapsed < 1200ULL) {
                    // Reject detach over confirmed stale pre-gesture window_off pixels! Keep DComp mounted
                    // and queue a post-WM_PAINT full-scope PWWindow::InvalidateRect so CSP renders fresh pixels.
                    io_expect_settle_blit = false;
                    stale_reject_latched_ = true;
                    stats.diag_settle_stale_wpre.fetch_add(1ULL, std::memory_order_relaxed);
                    if (paint_rend_us == 0u) {
                        stats.diag_settle_blit_rend0.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                    if ((now_ms - last_settle_reinv_ms_) >= 50ULL) {
                        last_settle_reinv_ms_ = now_ms;
                        HWND h = presenter.active_hwnd();
                        if (h && IsWindow(h) && !sc.empty()) {
                            invalidate_canvas_window(h, sc);
                        }
                    }
                    return;
                }
                if (stale_reject_latched_ && !has_gpu_settle_sample && elapsed < 1200ULL) {
                    // Do not fail open after a confirmed stale reject if the next blit had no valid GPU sample.
                    io_expect_settle_blit = false;
                    stats.diag_settle_stale_nosample.fetch_add(1ULL, std::memory_order_relaxed);
                    if ((now_ms - last_settle_reinv_ms_) >= 50ULL) {
                        last_settle_reinv_ms_ = now_ms;
                        HWND h = presenter.active_hwnd();
                        if (h && IsWindow(h) && !sc.empty()) {
                            invalidate_canvas_window(h, sc);
                        }
                    }
                    return;
                }
                stale_reject_latched_ = false;
                io_expect_settle_blit = false;
                if (mip_l0_stale_rejects() > session_start_mip_l0s_) {
                    stats.diag_settle_mip_stale.fetch_add(1ULL, std::memory_order_relaxed);
                }
                // Issue #111 P0: defer detach until AFTER EndPaint + GdiFlush() + DwmFlush()!
                pending_settle_from_ceiling_ = false;
                pending_settle_repaint_ = false;
                pending_settle_detach_.store(true, std::memory_order_release);
                if (blit_hwnd && IsWindow(blit_hwnd)) {
                    ::PostMessageW(blit_hwnd, WM_NULL, 0, 0);
                }
            }
            return;
        }
        if ((session_.phase == gp::SessionPhase::SettlePaint || session_.phase == gp::SessionPhase::SettleBlit) &&
            stop_stamp_ms_ > 0ULL) {
            const uint64_t now_ms  = GetTickCount64();
            const uint64_t elapsed = (now_ms >= stop_stamp_ms_) ? (now_ms - stop_stamp_ms_) : 0ULL;
            if (elapsed >= 1500ULL) {
                // Emergency ceiling: never leave the DComp overlay stuck forever if CSP stopped painting.
                pending_settle_from_ceiling_ = true;
                pending_settle_repaint_ = true;
                pending_settle_detach_.store(true, std::memory_order_release);
                if (blit_hwnd && IsWindow(blit_hwnd)) {
                    ::PostMessageW(blit_hwnd, WM_NULL, 0, 0);
                }
            } else if (elapsed > 250ULL && (now_ms - last_settle_reinv_ms_) >= 200ULL) {
                // Keep DComp mounted while re-invalidating the full scope via PWWindow::InvalidateRect
                // so CSP paints fresh pixels over its pre-pan window buffer before we ever detach.
                last_settle_reinv_ms_ = now_ms;
                HWND h = presenter.active_hwnd();
                if (h && IsWindow(h) && !sc.empty()) {
                    invalidate_canvas_window(h, sc);
                }
            }
        }
    }

    void release_all(D3D11FlipPresenter& presenter, bool repaint_hwnd) noexcept {
        stop_preplan_worker();
        invalidate_same_frame_reuse();
        clear_doc_te_bloom();
        scene_reader_.clear_surface_cache();
        gp::SessionEffects eff{};
        session_ = gp::reduce_session(session_, gp::SessionEvent::DisableOrStockMode, eff);
        session_fallback_doc_         = 0ULL;
        light_brush_doc_id_           = 0ULL;
        clear_pending_settle_latch(/*count_cancel=*/false);
        pending_settle_from_fallback_ = false;
        pending_settle_repaint_       = false;
        force_settle_reinv_sent_      = false;
        expected_settle_off_          = nullptr;
        interactive_mode_.store(0u, std::memory_order_relaxed);
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
        presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, repaint_hwnd);
        engine_.release_all();
        bump_pose_salt(); // E82 pose cache: every pose page died with the arenas
        presenter.composition_host().unregister_device_user(CompositionDeviceUser::Engine82); // P0-3 registry
        note_vram_telemetry();
        pre_job_.release_buffers();
        pre_scene_     = gp::FrameScene{};
        pre_surfaces_  = gp::SurfaceTable{};
        scene_scratch_ = gp::FrameScene{};
        surf_scratch_  = gp::SurfaceTable{};
        clear_lazy_session_state(); // I-TEARDOWN: DisableOrStockMode (UI thread)
        release_adjust_session_state();
        stats.vram_bytes.store(0ULL, std::memory_order_relaxed);
    }

    // Lock-free background check: true when playback has been idle long enough to reclaim VRAM or idle D3D11 device.
    // critical_pressure (pause_comp) keeps the 5s reclaim; mild pressure waits 20s (idle_reclaim_timeout_ms).
    bool needs_idle_reclaim(uint64_t now_ms, bool under_pressure, uint64_t idle_timeout_ms = 45000ULL, bool has_idle_device = false,
                            bool critical_pressure = true) const noexcept {
        if (stats.vram_bytes.load(std::memory_order_relaxed) == 0ULL && !has_idle_device) return false;
        if (stats.last_phase.load(std::memory_order_relaxed) != static_cast<uint32_t>(gp::SessionPhase::Idle)) return false;
        if (vram_release_pending_.load(std::memory_order_relaxed)) return true;   // over the GPU budget: first idle moment
        const uint64_t last_ms = last_active_ms_.load(std::memory_order_relaxed);
        if (last_ms == 0ULL || now_ms < last_ms) return false;
        const uint64_t eff = idle_reclaim_timeout_ms(under_pressure, under_pressure && critical_pressure, idle_timeout_ms,
                                                     idle_pressure_ms_cfg_.load(std::memory_order_relaxed));
        return (now_ms - last_ms) >= eff;
    }

    // ---- test seams (csp_turbo_tests.exe) ----
    void debug_budget_poll(uint64_t budget, uint64_t usage) noexcept { note_budget_poll(budget, usage); }
    void debug_mark_active(uint64_t now_ms) noexcept { last_active_ms_.store(now_ms, std::memory_order_relaxed); }

    // Must be called on the UI thread! Two-tier idle reclaim:
    //   Tier 1 (45s normal / 20s mild pressure / 5s critical pressure): frees 100% of heavy Engine 82 VRAM
    //           (~1-2 GB) + scratch RAM and flushes/trims WDDM PrivateUsage, keeping the lightweight D3D11
    //           device + precompiled shaders warm so resuming scrubbing after a short break has 0 ms cold setup!
    //   Tier 2 (300s normal / 20s mild / 5s critical): shuts down the idle D3D11 device (reclaiming
    //           driver threads) when full-window flip is OFF and no other engine uses the device.
    bool maybe_reclaim_idle_vram(
        uint64_t            now_ms,
        D3D11FlipPresenter& presenter,
        bool                under_pressure,
        uint64_t            idle_timeout_ms = 45000ULL,
        bool                keep_device = false,
        uint64_t            device_idle_timeout_ms = 300000ULL,
        bool                critical_pressure = true
    ) noexcept {
        if (session_.phase != gp::SessionPhase::Idle) return false;
        const uint64_t last_ms = last_active_ms_.load(std::memory_order_relaxed);
        if (last_ms == 0ULL || now_ms < last_ms) return false;
        const uint64_t idle_ms = now_ms - last_ms;
        // P0-3: never count the shared device as idle while another CompositionHost layer is mounted or another
        // engine (72 / 83) still holds resources on it; Engine 82's own registration is released only on Tier 2.
        const bool can_drop_dev = !keep_device && presenter.has_live_device() &&
                                  (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::None) &&
                                  !presenter.composition_host().any_layer_mounted() &&
                                  !presenter.composition_host().has_device_users_except(CompositionDeviceUser::Engine82);
        const bool drop_dev_now = can_drop_dev && should_shutdown_idle_d3d_device(idle_ms, under_pressure, device_idle_timeout_ms,
                                                                                  critical_pressure);
        const bool drop_vram_now = needs_idle_reclaim(now_ms, under_pressure, idle_timeout_ms, false, critical_pressure);
        if (!drop_vram_now && !drop_dev_now) return false;
        if (drop_vram_now) {
            take_vram_release_request();
            wait_and_cancel_preplan();
            invalidate_same_frame_reuse();
            clear_doc_te_bloom();
            scene_reader_.clear_surface_cache();
            engine_.release_all();
            bump_pose_salt(); // E82 pose cache: every pose page died with the arenas
            note_vram_telemetry();
            pre_job_.release_buffers();
            pre_scene_     = gp::FrameScene{};
            pre_surfaces_  = gp::SurfaceTable{};
            scene_scratch_ = gp::FrameScene{};
            surf_scratch_  = gp::SurfaceTable{};
            clear_lazy_session_state(); // I-TEARDOWN: Idle (UI thread)
            presenter.release_warm_playback_swapchain();
            stats.vram_bytes.store(0ULL, std::memory_order_relaxed);
        }
        if (drop_dev_now) {
            presenter.composition_host().unregister_device_user(CompositionDeviceUser::Engine82); // P0-3 registry
            presenter.shutdown_if_idle(keep_device);
        } else {
            presenter.trim_device_memory();
        }
        return true;
    }

    void request_parity_dump(const char* bmp_path) noexcept {
        if (bmp_path && bmp_path[0]) {
            std::snprintf(parity_bmp_path_, sizeof(parity_bmp_path_), "%s", bmp_path);
        } else {
            parity_bmp_path_[0] = '\0';
        }
        parity_dump_ready_.store(false, std::memory_order_release);
        want_parity_dump_.store(true, std::memory_order_release);
    }

    bool get_parity_dump_result(int32_t& out_w, int32_t& out_h, uint64_t& out_fnv) const noexcept {
        if (!parity_dump_ready_.load(std::memory_order_acquire)) return false;
        out_w   = parity_w_;
        out_h   = parity_h_;
        out_fnv = parity_fnv_;
        return true;
    }

    const D3D11FlipRect& last_scope_rect() const noexcept { return last_scope_rc_; }

    D3D11FlipRect active_settle_scope(const D3D11FlipPresenter& presenter) const noexcept {
        if (!settle_target_scope_.empty()) return settle_target_scope_;
        const D3D11FlipRect sc = presenter.scope_rect();
        return !sc.empty() ? sc : last_scope_rc_;
    }

    // Lock-free O(log N) exact document TileEntry range table (0% false positives AND 0% false negatives!).
    // Rejects all UI/Timeline/window_off TileEntry writes so Same-Frame Reuse & SurfaceDesc cache stay 100% hot!
    // `is_doc_tile_confirmed(te)` returns true ONLY when the table is active AND `te` matches a document Level-0
    // range (safe to trust even inside ScopedCanvasViewportOp).
    bool is_doc_tile_confirmed(const void* te) const noexcept {
        if (!doc_te_active_.load(std::memory_order_acquire) || !te) return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(te);
        for (int tries = 0; tries < 4; ++tries) {
            const uint32_t seq0 = doc_te_seq_.load(std::memory_order_acquire);
            if (seq0 & 1u) continue;
            const uint32_t n = doc_te_count_;
            if (n == 0u) return false;
            if (p < doc_te_ranges_[0].lo || p >= doc_te_ranges_[n - 1u].hi) {
                if (doc_te_seq_.load(std::memory_order_acquire) == seq0) return false;
                continue;
            }
            uint32_t lo = 0u, hi = n;
            while (lo < hi) {
                const uint32_t mid = lo + ((hi - lo) >> 1);
                if (doc_te_ranges_[mid].hi <= p) lo = mid + 1u;
                else hi = mid;
            }
            const bool hit = (lo < n && p >= doc_te_ranges_[lo].lo && p < doc_te_ranges_[lo].hi);
            if (doc_te_seq_.load(std::memory_order_acquire) == seq0) return hit;
        }
        return false;
    }

    bool might_be_doc_tile(const void* te) const noexcept {
        if (!doc_te_active_.load(std::memory_order_acquire) || !te) return true;
        const uintptr_t p = reinterpret_cast<uintptr_t>(te);
        for (int tries = 0; tries < 4; ++tries) {
            const uint32_t seq0 = doc_te_seq_.load(std::memory_order_acquire);
            if (seq0 & 1u) continue;
            const uint32_t n = doc_te_count_;
            if (n == 0u) return true;
            if (p < doc_te_ranges_[0].lo || p >= doc_te_ranges_[n - 1u].hi) {
                if (doc_te_seq_.load(std::memory_order_acquire) == seq0) return false;
                continue;
            }
            uint32_t lo = 0u, hi = n;
            while (lo < hi) {
                const uint32_t mid = lo + ((hi - lo) >> 1);
                if (doc_te_ranges_[mid].hi <= p) lo = mid + 1u;
                else hi = mid;
            }
            const bool hit = (lo < n && p >= doc_te_ranges_[lo].lo && p < doc_te_ranges_[lo].hi);
            if (doc_te_seq_.load(std::memory_order_acquire) == seq0) return hit;
        }
        return true; // conservative fallback under rare concurrent rebuild
    }

    // Exposed for unit tests (Issue #93).
    void test_update_doc_te_bloom(uint64_t doc_id, const gp::SurfaceTable& surfaces) noexcept {
        update_doc_te_bloom(doc_id, surfaces);
    }

private:
    struct TeRange {
        uintptr_t lo = 0u;
        uintptr_t hi = 0u;
    };

    void clear_doc_te_bloom() noexcept {
        doc_te_active_.store(false, std::memory_order_release);
        doc_te_seq_.fetch_add(1u, std::memory_order_acq_rel);
        doc_te_count_ = 0u;
        doc_te_seq_.fetch_add(1u, std::memory_order_release);
        doc_te_doc_id_ = 0ULL;
        doc_te_sig_    = 0ULL;
    }

    void update_doc_te_bloom(uint64_t doc_id, const gp::SurfaceTable& surfaces) noexcept {
        if (doc_id == 0ULL || surfaces.descs.size() <= 1u) return;
        // Hash every surface's Level-0 TileEntry range so cel switches and layer swaps with identical
        // surface count always rebuild doc_te_ranges_ cleanly.
        uint64_t sig = 0xCBF29CE484222325ULL;
        for (size_t i = 1u; i < surfaces.descs.size(); ++i) {
            const auto& sd = surfaces.descs[i];
            if (sd.num_levels == 0u) continue;
            const uint8_t nlv = std::min<uint8_t>(sd.num_levels, static_cast<uint8_t>(gp::kMaxLod + 1u));
            for (uint8_t lv = 0u; lv < nlv; ++lv) {
                const auto& li = sd.levels[lv];
                if (!li.valid || !li.te_beg || li.tiles_x <= 0 || li.tiles_y <= 0) continue;
                sig ^= reinterpret_cast<uint64_t>(li.te_beg); sig *= 0x100000001B3ULL;
                sig ^= (static_cast<uint64_t>(lv) << 48) |
                       (static_cast<uint64_t>(static_cast<uint32_t>(li.tiles_x)) << 24) |
                        static_cast<uint64_t>(static_cast<uint32_t>(li.tiles_y));
                sig *= 0x100000001B3ULL;
            }
        }
        if (doc_te_active_.load(std::memory_order_relaxed) &&
            doc_te_doc_id_ == doc_id &&
            doc_te_sig_ == sig) {
            return;
        }
        TeRange tmp[kMaxTeRanges];
        uint32_t cnt = 0u;
        bool overflow = false;
        for (size_t i = 1u; i < surfaces.descs.size() && !overflow; ++i) {
            const auto& sd = surfaces.descs[i];
            if (sd.num_levels == 0u) continue;
            const uint8_t nlv = std::min<uint8_t>(sd.num_levels, static_cast<uint8_t>(gp::kMaxLod + 1u));
            for (uint8_t lv = 0u; lv < nlv; ++lv) {
                const auto& li = sd.levels[lv];
                if (!li.valid || !li.te_beg || li.tiles_x <= 0 || li.tiles_y <= 0) continue;
                if (cnt >= kMaxTeRanges) { overflow = true; break; }
                const uintptr_t p0 = reinterpret_cast<uintptr_t>(li.te_beg);
                const size_t span  = static_cast<size_t>(li.tiles_x) * static_cast<size_t>(li.tiles_y) * 0x48u;
                tmp[cnt++] = TeRange{ p0, p0 + span };
            }
        }
        if (overflow || cnt == 0u) {
            clear_doc_te_bloom();
            return;
        }
        std::sort(tmp, tmp + cnt, [](const TeRange& a, const TeRange& b) noexcept {
            return (a.lo != b.lo) ? (a.lo < b.lo) : (a.hi < b.hi);
        });
        // Merge overlapping/adjacent ranges for even tighter binary search
        uint32_t merged = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            if (merged > 0u && tmp[i].lo <= tmp[merged - 1u].hi) {
                if (tmp[i].hi > tmp[merged - 1u].hi) tmp[merged - 1u].hi = tmp[i].hi;
            } else {
                tmp[merged++] = tmp[i];
            }
        }
        doc_te_seq_.fetch_add(1u, std::memory_order_acq_rel);
        std::memcpy(doc_te_ranges_, tmp, static_cast<size_t>(merged) * sizeof(TeRange));
        doc_te_count_ = merged;
        doc_te_seq_.fetch_add(1u, std::memory_order_release);
        doc_te_doc_id_ = doc_id;
        doc_te_sig_    = sig;
        doc_te_active_.store(true, std::memory_order_release);
    }
    static bool mask_render_before_playing_seh(void* play_settings, int32_t& out_saved) noexcept {
        out_saved = 0;
        if (!play_settings) return false;
        __try {
            auto* field = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(play_settings) + 0x24);
            out_saved = *field;
            *field = 0;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // budget_hint: a budget sampled before the arenas were released (0 = sample now). Windows keeps charging freed
    // textures to the process for a moment, which would make the card look full right after our own release.
    bool ensure_engine_ready(D3D11FlipPresenter& presenter, int32_t canvas_w = 0, int32_t canvas_h = 0,
                             uint64_t budget_hint = 0ULL) noexcept {
        if (!presenter.ensure_device()) {
            stats.init_fail_step.store(1u, std::memory_order_relaxed);
            return false;
        }
        const auto dref = presenter.device_ref();
        if (!dref.dev || !dref.ctx) {
            stats.init_fail_step.store(2u, std::memory_order_relaxed);
            return false;
        }
        if (engine_.is_ready() && engine_.device_gen() == dref.device_gen) {
            return true;
        }
        const uint64_t pres_bytes = presenter.vram_bytes_estimate();
        gp::EngineVramConfig vcfg{};
        vcfg.caps     = current_frame_caps(canvas_w, canvas_h);
        vcfg.lut_mb   = lut_vram_mb_cfg_;
        vcfg.external = pres_bytes;
        vcfg.memo_share_pct = memo_share_pct_cfg_;
        const uint64_t budget = budget_hint ? budget_hint : current_vram_budget(presenter);
        if (!engine_.init(dref.dev, dref.ctx, dref.device_gen, budget, vcfg)) {
            if (dref.dev) {
                const HRESULT rhr = dref.dev->GetDeviceRemovedReason();
                if (FAILED(rhr)) presenter.handle_device_lost_hr(rhr);
            }
            if (engine_.last_plan_status() == gp::VramPlanStatus::BudgetTooSmall) {
                stats.gp_budget_refusals.fetch_add(1, std::memory_order_relaxed);
                stats.last_reject_mask.store(gp::kIneligBudgetTooSmall, std::memory_order_relaxed);
                stats.init_fail_step.store(4u, std::memory_order_relaxed);
            } else {
                stats.init_fail_step.store(3u, std::memory_order_relaxed);
            }
            return false;
        }
        note_vram_telemetry();
        presenter.composition_host().register_device_user(CompositionDeviceUser::Engine82); // P0-3 registry
        stats.init_fail_step.store(0u, std::memory_order_relaxed);
        return true;
    }

    // WDDM backs Engine 82 VRAM in PrivateUsage: everything else the process holds (minus what the
    // engine and presenter already charge to the ledger) is CSP's own commit.
    uint64_t current_vram_budget(const D3D11FlipPresenter& presenter) noexcept {
        const auto dref = presenter.device_ref();
        const uint64_t pres_bytes = presenter.vram_bytes_estimate();
        const uint64_t ours       = engine_.ledger().residue() + pres_bytes;
        const uint64_t priv_tot   = csp_priv_usage_bytes_.load(std::memory_order_relaxed);
        const uint64_t non_e82    = (priv_tot > ours) ? (priv_tot - ours) : 0ULL;
        E82AutoBudgetIn in{};
        in.cfg_mb               = vram_mb_cfg_;
        in.dedicated_vram_bytes = dref.dedicated_vram_bytes;
        in.csp_mem_limit_bytes  = csp_mem_limit_bytes_.load(std::memory_order_relaxed);
        in.non_e82_priv_bytes   = non_e82;
        in.external_vram_bytes  = pres_bytes;
        in.exempt_hook_active   = vram_exempt::hook_active() && is_enabled();
        uint64_t dxgi_budget = 0ULL, dxgi_usage = 0ULL;
        if (vram_exempt::query_local_video_memory(dref.dev, dxgi_budget, dxgi_usage, in.unified_memory)) {
            vram_exempt::note_local_sample(dxgi_budget, dxgi_usage, in.unified_memory);
            const uint64_t others = (dxgi_usage > ours) ? (dxgi_usage - ours) : 0ULL;
            in.gpu_free_bytes = (dxgi_budget > others) ? (dxgi_budget - others) : 0ULL;
        }
        in.gpu_local_budget = dxgi_budget;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            in.avail_phys_bytes = ms.ullAvailPhys;
            in.total_phys_bytes = ms.ullTotalPhys;
        }
        const uint64_t b = compute_e82_auto_vram_budget_ex(in);
        stats.gp_auto_budget_bytes.store(b, std::memory_order_relaxed);
        stats.gp_auto_budget_gpu_sized.store((in.cfg_mb <= 0 && in.exempt_hook_active) ? 1u : 0u, std::memory_order_relaxed);
        return b;
    }

    // FrameWindow reservation from the largest monitor (device pixels), capped to the active document's
    // snapped LOD-0 canvas bounds so smaller canvases unlock full PagePool headroom inside tight budgets.
    static gp::FrameWindowCaps current_frame_caps(int32_t canvas_w = 0, int32_t canvas_h = 0) noexcept {
        int32_t mw = 0, mh = 0;
        largest_monitor_px(mw, mh);
        return gp::frame_window_caps_for_doc(mw, mh, canvas_w, canvas_h);
    }

    static void largest_monitor_px(int32_t& out_w, int32_t& out_h) noexcept {
        struct Acc {
            int32_t ws[16]{};
            int32_t hs[16]{};
            size_t  n = 0;
        } acc{};
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                auto* a = reinterpret_cast<Acc*>(lp);
                if (a->n < 16u) {
                    a->ws[a->n] = static_cast<int32_t>(mi.rcMonitor.right - mi.rcMonitor.left);
                    a->hs[a->n] = static_cast<int32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top);
                    ++a->n;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&acc));
        int32_t bw = 0, bh = 0;
        pick_largest_monitor_area_px(acc.ws, acc.hs, acc.n, bw, bh);
        out_w = (bw > 0) ? bw : GetSystemMetrics(SM_CXSCREEN);
        out_h = (bh > 0) ? bh : GetSystemMetrics(SM_CYSCREEN);
    }

    // Session arm (Idle -> Armed, I-VRAM-ORDER): re-sample non-E82 private usage + presenter bytes and
    // re-plan the fixed reservations; a monitor or canvas-cap change re-reserves the FrameWindow cleanly.
    bool rearm_vram_budget(D3D11FlipPresenter& presenter, int32_t canvas_w = 0, int32_t canvas_h = 0) noexcept {
        if (!engine_.is_ready()) return false;
        const gp::FrameWindowCaps caps = current_frame_caps(canvas_w, canvas_h);
        const gp::FrameWindowCaps cur  = engine_.frame_caps();
        const uint64_t budget = current_vram_budget(presenter);
        // Over the GPU budget last session: rebudget() never shrinks live arenas, so give them back first.
        const bool give_back = take_vram_release_request();
        if (give_back || caps.cap_w != cur.cap_w || caps.cap_h != cur.cap_h) {
            wait_and_cancel_preplan();
            invalidate_same_frame_reuse();
            engine_.release_all();
            bump_pose_salt(); // E82 pose cache: every pose page died with the arenas
            if (!ensure_engine_ready(presenter, canvas_w, canvas_h, budget)) return false;
        }
        const uint64_t pres_bytes = presenter.vram_bytes_estimate();
        stats.gp_vram_presenter_bytes.store(pres_bytes, std::memory_order_relaxed);
        const uint32_t pose_cap0 = engine_.pose_cap_slots();
        if (!engine_.rebudget(budget, pres_bytes)) {
            stats.gp_budget_refusals.fetch_add(1, std::memory_order_relaxed);
            stats.last_reject_mask.store(gp::kIneligBudgetTooSmall, std::memory_order_relaxed);
            stats.init_fail_step.store(4u, std::memory_order_relaxed);
            return false;
        }
        // The pool grew (a GPU-sized budget): a thrash guard frozen at the old cap would keep Pose3D pinned at it.
        if (engine_.pose_cap_slots() > pose_cap0) unfreeze_pose_admission();
        note_vram_telemetry();
        return true;
    }

    void unfreeze_pose_admission() noexcept {
        if (pose_admission_.frozen) stats.gp_pose_unfreezes.fetch_add(1, std::memory_order_relaxed);
        gp::pose_admission_reset(pose_admission_);
        engine_.set_pose_frozen(false);
        stats.gp_pose_frozen.store(0u, std::memory_order_relaxed);
    }

    // Per rendered frame (UI thread): GPU timestamps, staging / hash-skip / ephemeral-memo counters, live E82 VRAM for
    // the dedicated-VRAM exemption, and a 250 ms throttled IDXGIAdapter3 LOCAL usage sample (the exemption's clamp).
    void publish_cpu_opt_telemetry() noexcept {
        stats.gp_gpu_us_last.store(engine_.gpu_us_last(), std::memory_order_relaxed);
        stats.gp_gpu_us_avg.store(engine_.gpu_us_avg(), std::memory_order_relaxed);
        stats.gp_gpu_query_frames.store(engine_.gpu_query_frames(), std::memory_order_relaxed);
        stats.gp_gpu_query_skips.store(engine_.gpu_query_skips(), std::memory_order_relaxed);
        stats.gp_staged_tiles.store(engine_.staged_tiles(), std::memory_order_relaxed);
        stats.gp_staged_batches.store(engine_.staged_batches(), std::memory_order_relaxed);
        stats.gp_staged_fallbacks.store(engine_.staged_fallbacks(), std::memory_order_relaxed);
        stats.gp_hash_skips.store(engine_.hash_skips(), std::memory_order_relaxed);
        stats.gp_memo_ephemeral_recycled.store(engine_.memo_ephemeral_recycled(), std::memory_order_relaxed);
        stats.gp_vram_staging_bytes.store(engine_.staging_bytes(), std::memory_order_relaxed);
        stats.gp_vram_residue.store(engine_.ledger().residue(), std::memory_order_relaxed);
        stats.gp_canon_cap_slots.store(engine_.canon_cap_slots(), std::memory_order_relaxed);
        const uint64_t now_ms = GetTickCount64();
        if (now_ms - dxgi_poll_ms_ >= 250ULL) {
            dxgi_poll_ms_ = now_ms;
            uint64_t b = 0ULL, u = 0ULL;
            bool unified = false;
            if (vram_exempt::query_local_video_memory(engine_.device(), b, u, unified)) {
                vram_exempt::note_local_sample(b, u, unified);
                note_budget_poll(b, u);
            }
        }
    }

    // Never releases here: a frame is on screen. The pools go at the next arm (rearm_vram_budget) or idle moment.
    void note_budget_poll(uint64_t budget, uint64_t usage) noexcept {
        if (budget_pressure_.poll(budget, usage)) vram_release_pending_.store(true, std::memory_order_relaxed);
    }
    bool take_vram_release_request() noexcept {
        if (!vram_release_pending_.exchange(false, std::memory_order_relaxed)) return false;
        vram_exempt::state().pressure_releases.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    void note_vram_telemetry() noexcept {
        const gp::VramLedger& led = engine_.ledger();
        stats.gp_vram_ledger_bytes.store(led.total(), std::memory_order_relaxed);
        stats.gp_vram_frame_bytes.store(led.live(gp::VramCat::Frame), std::memory_order_relaxed);
        stats.gp_vram_lut_bytes.store(led.plan().lut_reserve, std::memory_order_relaxed);
        stats.gp_vram_residue.store(led.residue(), std::memory_order_relaxed);
        stats.gp_vram_presenter_bytes.store(led.live(gp::VramCat::Presenter), std::memory_order_relaxed);
        stats.gp_vram_arena_headroom.store(led.plan().arena_headroom, std::memory_order_relaxed);
        stats.gp_window_shifts.store(engine_.window_shifts(), std::memory_order_relaxed);
        stats.gp_window_reallocs.store(engine_.window_reallocs(), std::memory_order_relaxed);
        stats.gp_window_refusals.store(engine_.window_refusals(), std::memory_order_relaxed);
        stats.gp_pool_exhausted_frames.store(engine_.pool_exhausted_frames(), std::memory_order_relaxed);
        stats.gp_memo_exhausted_frames.store(engine_.memo_exhausted_frames(), std::memory_order_relaxed);
        stats.gp_hint_y_strips.store(engine_.hint_y_strips(), std::memory_order_relaxed);
        stats.gp_memo_need_last.store(engine_.memo_need_last(), std::memory_order_relaxed);
    }

    // Visible tile window at composite LOD `lod_k` through the unified ViewMap (+ edge apron, P2-4).
    // matrix6 maps view -> CSP's view mip level; a capped (finer) composite LOD scales it by 2^(mip - lod).
    static void compute_view_window(
        const CspSceneReader::ViewSnapshot& snap, uint8_t view_mip, uint8_t lod_k,
        int32_t& out_lod_w, int32_t& out_lod_h, double& out_mip_scale, gp::ViewWindow& out_win
    ) noexcept {
        compute_view_window_for_lod(snap.vp, snap.canvas_w, snap.canvas_h, view_mip, lod_k,
                                    out_lod_w, out_lod_h, out_mip_scale, out_win);
    }

    // ------------------------------------------------------------------------
    // PR 1C: UI-thread lazy materialization (I-UI-ORDER / I-UI-TOKEN / I-MAT-INVAL / I-SEH-LATCH)
    // ------------------------------------------------------------------------
public:
    // Section 4.11 (pure): true when the UI thread must run before the frame can be compiled: any ProxyFx layer,
    // any always-ensure lazy surface that is not pose-keyed (color or mask), or any pose-keyed surface with a
    // non-resident occupied tile inside `win` (collect_lazy_reqs would be non-empty).
    // E82 canonical 3D: a canonical layer needs the UI thread only when its coverage of the window is incomplete
    // (`canon_covered(ref)`); its real cache (kLazyCanonSrc) never does on its own.
    template <typename PoseResidentT, typename CanonCoveredT>
    static bool needs_ui_materialize_pure(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces,
                                          const gp::ViewWindow& win, PoseResidentT&& pose_resident,
                                          CanonCoveredT&& canon_covered) noexcept {
        if (!sc.proxy_fx.empty()) return true; // PR 3B: PagePool-first ProxyFx check runs on the UI thread every paint
        for (const gp::CanonLayerRef& cr : sc.canon) {
            if (!canon_covered(cr)) return true;
        }
        for (const gp::LazyLayerRef& lz : sc.lazy) {
            if ((lz.flags & gp::kLazyCanonSrc) != 0u) continue;
            const gp::SurfaceDesc* cd = surfaces.get(lz.color);
            if (lz.mask.valid()) {
                const gp::SurfaceDesc* md = surfaces.get(lz.mask);
                if (!md || (md->lazy_flags & gp::kLazyAlwaysEnsure) != 0u) return true; // keyframed mask: not pose-keyed
            }
            if (cd && cd->is_pose_keyed()) {
                if (!pose_window_resident(*cd, win, pose_resident)) return true;
                continue;
            }
            if ((lz.flags & gp::kLazyAlwaysEnsure) != 0u) return true;
        }
        return false;
    }
    template <typename PoseResidentT>
    static bool needs_ui_materialize_pure(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces,
                                          const gp::ViewWindow& win, PoseResidentT&& pose_resident) noexcept {
        return needs_ui_materialize_pure(sc, surfaces, win, pose_resident, [](const gp::CanonLayerRef&) noexcept { return false; });
    }

    // Every occupied tile of a pose surface inside `win` (at the window LOD) is resident.
    template <typename PoseResidentT>
    static bool pose_window_resident(const gp::SurfaceDesc& sd, const gp::ViewWindow& win, PoseResidentT&& pose_resident,
                                     uint32_t* out_total = nullptr, uint32_t* out_resident = nullptr) noexcept {
        uint32_t total = 0u, res = 0u;
        int32_t tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
        if (gp::lazy_surface_tile_rect(sd, win, tx0, ty0, tx1, ty1)) {
            for (int32_t ty = ty0; ty < ty1; ++ty) {
                for (int32_t tx = tx0; tx < tx1; ++tx) {
                    if (!sd.tile_occupied_at_lod(win.lod.k, tx, ty)) continue;
                    ++total;
                    if (pose_resident(sd, win.lod, gp::TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) })) ++res;
                    else if (!out_total) return false;
                }
            }
        }
        if (out_total) *out_total = total;
        if (out_resident) *out_resident = res;
        return res == total;
    }
private:

    bool needs_ui_materialize(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces, const gp::ViewWindow& win) const noexcept {
        std::vector<gp::TileXY> tmp;
        return needs_ui_materialize_pure(sc, surfaces, win,
            [this](const gp::SurfaceDesc& sd, gp::Lod l, gp::TileXY t) noexcept { return engine_.pose_color_resident(sd, l, t); },
            [&](const gp::CanonLayerRef& cr) noexcept {
                const gp::SurfaceDesc* cd = surfaces.get(cr.canon);
                if (!cd || canon_driver_.is_latched(cr.real_key) || !canon_sentinel_clear(cr.real_key)) return false;
                try { return engine_.canon_missing_tiles(*cd, cr, win, tmp); } catch (...) { return false; }
            });
    }
    bool canon_sentinel_clear(uint64_t real_key) const noexcept {
        const gp::CanonLayerState* ls = canon_driver_.find(real_key);
        return !ls || !ls->sentinel.due;
    }

    // ------------------------------------------------------------------------
    // E82 pose-keyed 3D cache (Sections 4.4 - 4.9). UI thread only.
    // ------------------------------------------------------------------------
    static bool pose_probe_thunk(void* ctx, const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile) {
        return static_cast<const GpuPlaybackController*>(ctx)->engine_.pose_color_resident(sd, lod, tile);
    }

    // Makes every pose page unreachable (doc / device change, release_all, sandbox trip, audit mismatch, key drift).
    // LRU reclaims the old pages; the fallback map and the thrash guard start over.
    void bump_pose_salt() noexcept {
        ++pose_salt_;
        pose_last_good_.clear();
        gp::pose_admission_reset(pose_admission_);
        engine_.set_pose_frozen(false);
        pose_admit_memo_.clear();
        // E82 canonical 3D (Section 3.10): every space becomes unreachable; CSP's partly refreshed caches are settled first.
        canon_settle();
        canon_driver_.clear();
        stats.gp_pose_salt.store(pose_salt_, std::memory_order_relaxed);
    }

    // After wait_preplan_done() / wait_and_cancel_preplan(): applies the pose settings, purges on disable and bumps
    // the salt on a document or device change; a pending session arm re-arms the audit and resets admission.
    void apply_pose_config_ui() noexcept {
        const bool want = pose_enabled_cfg_.load(std::memory_order_acquire) && is_enabled() && !gp::CspSandbox::tripped();
        // Canonical design Section 4.4: at most one salt bump per call; the first device / document bump nothing.
        const bool ready = engine_.is_ready();
        PoseConfigStep step = pose_config_transition(pose_cfg_state_, want, ready, ready ? engine_.device_gen() : 0ULL, session_.doc_id);
        const bool want_canon = want && canon_enabled_cfg_.load(std::memory_order_relaxed);
        if (want_canon != canon_applied_) {
            // Setting off / Stock Mode / disabled (Section 3.10): purge (canonical slots too) and one salt bump.
            if (!want_canon && ready) step.purge = true;
            step.bump = true;
            canon_applied_ = want_canon;
        }
        if (step.purge) {
            canon_settle();
            engine_.purge_poses();
            canon_driver_.clear();
        }
        pose_enabled_applied_ = pose_cfg_state_.applied;
        engine_.set_pose_limits(pose_vram_pct_cfg_.load(std::memory_order_relaxed), pose_max_poses_cfg_.load(std::memory_order_relaxed));
        if (step.bump) bump_pose_salt();
        if (pose_arm_pending_) {
            canon_driver_.arm_session(); // E82 canonical 3D: sentinel audit on the first paint that shows it
            pose_arm_pending_    = false;
            pose_audit_armed_    = pose_enabled_applied_;
            pose_audit_arm_age_  = 0u;
            pose_audited_.clear();
            gp::pose_admission_reset(pose_admission_);
            engine_.set_pose_frozen(false);
        }
    }

    void fill_pose_ctx(bool playing, const gp::ViewWindow& win = gp::ViewWindow{}, uint64_t content_gen = 0ULL,
                       uint64_t tile_write_seq = 0ULL) noexcept {
        // E82 pose hygiene (Section 4.2): the admit memo lives for one (content_gen, tile_write_seq).
        pose_admit_memo_.begin(content_gen, tile_write_seq);
        pose_ctx_win_   = win;
        pose_ctx_quiet_ = true; // called after wait_preplan_done() / wait_and_cancel_preplan()
        CspSceneReader::PoseCtx c{};
        Timeline3DState& t3 = timeline_3d_state();
        c.enabled          = pose_enabled_applied_ && !gp::CspSandbox::tripped();
        c.playing          = playing;
        // Section 4.4 guard 2: live 3D edit outside playback -> today's always-ensure path for this paint.
        c.bypass_live_edit = !playing && t3.is_actively_drawing_non_playback();
        c.frame_bits       = t3.read_frame_bits_seh(playing, /*is_post_render=*/true);
        c.edit_epoch_3d    = t3.edit_epoch_3d.load(std::memory_order_acquire);
        c.pose_salt        = pose_salt_;
        c.last_good        = &pose_last_good_;
        c.admit            = &GpuPlaybackController::admit_thunk;
        c.admit_ctx        = this;
        c.canon_enabled    = c.enabled && canon_applied_;
        c.lod_k            = win.lod.k;
        c.subpixel         = canon_subpixel_cfg_.load(std::memory_order_relaxed);
        c.snap_allowed     = canon_snap_cfg_.load(std::memory_order_relaxed) && sandbox_.can_invalidate();
        c.phase_div        = static_cast<uint8_t>(canon_phase_div_cfg_.load(std::memory_order_relaxed));
        c.canon_gen        = canon_sig();
        c.canon_state      = &GpuPlaybackController::canon_state_thunk;
        c.canon_ctx        = this;
        scene_reader_.set_pose_ctx(c);
    }

    // ---- E82 pose hygiene (canonical design Section 4.2): admission callback of the scene reader (UI thread). ----
    static gp::PoseAdmit admit_thunk(void* ctx, const gp::SurfaceDesc& sd) {
        return static_cast<GpuPlaybackController*>(ctx)->admit_pose(sd);
    }
    gp::PoseAdmit admit_pose(const gp::SurfaceDesc& sd) noexcept {
        const uint64_t pgk = sd.page_key();
        gp::PoseAdmit memo = gp::PoseAdmit::Admit;
        if (pose_admit_memo_.find(pgk, memo)) return memo; // Z8: the pre-plan build and both paint builds agree
        if (!pose_ctx_quiet_ || !engine_.is_ready() || pose_ctx_win_.empty()) return gp::PoseAdmit::Admit; // not memoized
        uint32_t total = 0u, res = 0u;
        auto resident = [this](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) noexcept { return engine_.pose_color_resident(s, l, t); };
        (void)pose_window_resident(sd, pose_ctx_win_, resident, &total, &res);
        const gp::PoseAdmit v = admit_pose_against(engine_, pgk, total - std::min(total, res), pose_admission_.frozen);
        if (v == gp::PoseAdmit::Demote) stats.gp_pose_demotes.fetch_add(1, std::memory_order_relaxed);
        pose_admit_memo_.set(pgk, v);
        return v;
    }
    static void canon_state_thunk(void* ctx, uint64_t real_key, bool& out_latched, bool& out_honored) {
        const auto* c = static_cast<const GpuPlaybackController*>(ctx);
        out_latched = c->canon_driver_.is_latched(real_key);
        out_honored = c->canon_driver_.snap_honored(real_key);
    }
    // Calibration / latch signature of every canonical layer (keys depend on it through decide_canon's snap / latched).
    uint64_t canon_sig() const noexcept {
        pose3d::PoseMix h;
        h.add_u64(canon_applied_ ? 0x43414E4F4EULL : 0ULL);
        h.add_u32(canon_subpixel_cfg_.load(std::memory_order_relaxed) ? 1u : 0u);
        h.add_u32(canon_snap_cfg_.load(std::memory_order_relaxed) ? 1u : 0u);
        h.add_u32(canon_phase_div_cfg_.load(std::memory_order_relaxed));
        uint64_t acc = 0ULL;
        for (const auto& kv : canon_driver_.debug_layers()) {
            pose3d::PoseMix e;
            e.add_u64(kv.first);
            e.add_u32(static_cast<uint32_t>(kv.second.cal.state));
            e.add_u32(kv.second.latched ? 1u : 0u);
            acc ^= e.finish_nonzero();
        }
        h.add_u64(acc);
        return h.finish_nonzero();
    }

    // Everything the pose keys of one build depend on beyond the layer itself (pre-plan match).
    uint64_t pose_ctx_sig() const noexcept {
        const CspSceneReader::PoseCtx& c = scene_reader_.pose_ctx();
        if (!c.enabled) return 0ULL;
        pose3d::PoseMix h;
        h.add_u32(c.bypass_live_edit ? 1u : 0u);
        h.add_u64(pose3d::canonical_frame_key_from_bits(c.frame_bits, Timeline3DState::kNoFrame));
        h.add_u64(c.edit_epoch_3d);
        h.add_u64(c.pose_salt);
        h.add_u32(c.canon_enabled ? (0x100u | c.lod_k) : 0u); // E82 canonical 3D: LOD, settings, calibration
        h.add_u64(c.canon_enabled ? c.canon_gen : 0ULL);
        return h.finish_nonzero();
    }

    // Arm audit / periodic audit pending for a scene that has pose layers.
    bool pose_audit_due(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces) const noexcept {
        if (!pose_enabled_applied_ || (!pose_audit_armed_ && !pose_audit_periodic_)) return false;
        for (const gp::LazyLayerRef& lz : sc.lazy) {
            const gp::SurfaceDesc* sd = surfaces.get(lz.color);
            if (sd && sd->is_pose_keyed()) return true;
        }
        return false;
    }

    // Section 4.8: one pose layer per paint (round robin) whose current pose is fully resident is forced Stale,
    // re-rendered and compared before replacing (arm audit: once per layer after each session arm).
    uint64_t pick_pose_audit_target(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces, const gp::ViewWindow& win) noexcept {
        if (!pose_enabled_applied_ || (!pose_audit_armed_ && !pose_audit_periodic_)) return 0ULL;
        if (pose_audit_armed_ && ++pose_audit_arm_age_ > 2u * gp::kPoseAdmissionWindow) pose_audit_armed_ = false; // never fully resident
        const size_t n = sc.lazy.size();
        bool any_unaudited = false;
        for (size_t k = 0u; k < n; ++k) {
            const size_t i = (pose_audit_cursor_ + k) % n;
            const gp::SurfaceDesc* sd = surfaces.get(sc.lazy[i].color);
            if (!sd || !sd->is_pose_keyed()) continue;
            const bool audited = pose_audited_.count(sd->stable_key) != 0u;
            if (audited && !pose_audit_periodic_) continue;
            any_unaudited = any_unaudited || !audited;
            auto res = [this](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) noexcept { return engine_.pose_color_resident(s, l, t); };
            if (!pose_window_resident(*sd, win, res)) continue;
            pose_audit_cursor_ = static_cast<uint32_t>((i + 1u) % n);
            return sd->stable_key;
        }
        if (pose_audit_armed_ && !any_unaudited) pose_audit_armed_ = false;
        return 0ULL;
    }

    // Per-frame bookkeeping: last good pose per surface, hit / miss frames, thrash guard, telemetry snapshot.
    void note_pose_frame(const gp::FrameScene& sc, const gp::SurfaceTable& surfaces, const gp::ViewWindow& win,
                         bool missed, uint32_t tiles_total_hint, uint32_t tiles_missed_hint) noexcept {
        const CspSceneReader::PoseBuildStats& bs = scene_reader_.pose_build_stats();
        stats.gp_pose_mode_frame_last.store(bs.mode_frame, std::memory_order_relaxed);
        stats.gp_pose_mode_xf_last.store(bs.mode_xf, std::memory_order_relaxed);
        if (bs.bypass != 0u) stats.gp_pose_bypass.fetch_add(bs.bypass, std::memory_order_relaxed);
        uint32_t layers = 0u, tiles_total = 0u, tiles_res = 0u;
        auto res = [this](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) noexcept { return engine_.pose_color_resident(s, l, t); };
        for (const gp::LazyLayerRef& lz : sc.lazy) {
            const gp::SurfaceDesc* sd = surfaces.get(lz.color);
            if (!sd || !sd->is_pose_keyed()) continue;
            ++layers;
            uint32_t tot = 0u, r = 0u;
            if (pose_window_resident(*sd, win, res, &tot, &r) && pose_last_good_.size() < 4096u) {
                try {
                    pose_last_good_[sd->stable_key] = sd->page_key(); // Section 4.7: fallback for later deferred frames
                } catch (...) {}
            }
            tiles_total += tot;
            tiles_res   += r;
        }
        stats.gp_pose_layers_last.store(layers, std::memory_order_relaxed);
        if (layers == 0u) {
            // No pose layer in this scene: the pool snapshot is still refreshed (never a stale poses_live / slots_live).
            publish_pose_pool_telemetry();
            return;
        }
        const bool hit = !missed;
        if (hit) stats.gp_pose_hit_frames.fetch_add(1, std::memory_order_relaxed);
        else     stats.gp_pose_miss_frames.fetch_add(1, std::memory_order_relaxed);
        const uint32_t tot_h = tiles_total_hint ? tiles_total_hint : tiles_total;
        stats.gp_pose_tiles_hit.fetch_add(tot_h - std::min<uint32_t>(tot_h, hit ? 0u : tiles_missed_hint), std::memory_order_relaxed);
        if (win != pose_adm_win_) { // window or LOD change: the thrash guard starts over
            pose_adm_win_ = win;
            gp::pose_admission_reset(pose_admission_);
        }
        const gp::PoolStats ps = engine_.pool_stats();
        const uint64_t ev = ps.pose_evictions;
        const uint32_t ev_delta = static_cast<uint32_t>(std::min<uint64_t>(ev - std::min<uint64_t>(ev, pose_evict_seen_), 0xFFFFFFFFULL));
        pose_evict_seen_ = ev;
        gp::pose_admission_note(pose_admission_, hit, ev_delta, static_cast<uint32_t>(ps.poses_live));
        engine_.set_pose_frozen(pose_admission_.frozen); // canonical allocations never evict a pose while frozen
        if (hit && pose_enabled_applied_) {
            const uint32_t every = pose_audit_every_cfg_.load(std::memory_order_relaxed);
            if (every != 0u && ++pose_hits_since_audit_ >= every) {
                pose_hits_since_audit_ = 0u;
                pose_audit_periodic_   = true;
            }
        }
        publish_pose_pool_telemetry();
    }

    void publish_pose_pool_telemetry() noexcept {
        const gp::PoolStats ps = engine_.pool_stats();
        stats.gp_pose_poses_live.store(static_cast<uint32_t>(ps.poses_live), std::memory_order_relaxed);
        stats.gp_pose_slots_live.store(static_cast<uint32_t>(ps.pose_pages_resident), std::memory_order_relaxed);
        stats.gp_pose_slots_cap.store(static_cast<uint32_t>(ps.pose_cap_slots), std::memory_order_relaxed);
        stats.gp_pose_evictions.store(ps.pose_evictions, std::memory_order_relaxed);
        stats.gp_pose_commit_fail.store(ps.pose_commit_fail, std::memory_order_relaxed);
        stats.gp_pose_frozen.store(pose_admission_.frozen ? 1u : 0u, std::memory_order_relaxed);
        stats.gp_canon_cap_slots.store(static_cast<uint32_t>(ps.canon_cap_slots), std::memory_order_relaxed);
        stats.gp_pose_dir_ok.store(engine_.debug_pose_dir_consistent() ? 1u : 0u, std::memory_order_relaxed);
    }

    // Section 4.6 steps 4-5 for one touched pose surface (UI thread, straight after the second build_scene; no CSP
    // code ran since EnsureRendered). Returns false on key drift.
    bool commit_pose_touched(const gp::SurfaceDesc& sd, const gp::MaterializeResult::Touched& t, uint64_t pose_key_before,
                             bool only_missing = false) noexcept {
        if (!gp::pose_commit_allowed(pose_key_before, &sd)) {
            stats.gp_pose_key_drift.fetch_add(1, std::memory_order_relaxed); // I-POSE-UI: commit nothing
            pose_salt_bump_pending_ = true;
            return false;
        }
        try {
            if (pose_px_.size() < 65536u) pose_px_.resize(65536u);
        } catch (...) {
            return false;
        }
        const bool audit = (pose_audit_cur_ != 0ULL && sd.stable_key == pose_audit_cur_);
        bool mismatch = false;
        uint32_t compared = 0u, committed = 0u, uniform = 0u;
        const uint64_t pgk = sd.page_key();
        const bool known_before = engine_.pose_known(pgk);
        gp::PoseAdmit verdict = gp::PoseAdmit::Admit;
        (void)pose_admit_memo_.find(pgk, verdict);
        const bool allow_evict = gp::pose_admit_evict(pose_admission_) && verdict != gp::PoseAdmit::Demote;
        if (!audit) {
            // I-POSE-ADMIT (Section 4.2): room is reserved before any pixel is packed or hashed; need counts only tiles
            // whose TileEntry holds a tile block (header read, no packing).
            uint32_t need = 0u;
            for (int32_t ty = t.ty0; ty < t.ty1; ++ty) {
                for (int32_t tx = t.tx0; tx < t.tx1; ++tx) {
                    const gp::TileXY tile{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                    if (!sd.tile_occupied_at_lod(t.lod.k, tx, ty) || engine_.pose_color_resident(sd, t.lod, tile)) continue;
                    if (only_missing && !tile_src_.is_ensured(sd.stable_key, t.lod.k, tile)) continue;
                    if (tile_src_.lazy_tile_has_block(sd, t.lod.k, tile)) ++need;
                }
            }
            if (!engine_.pose_reserve(pgk, need, allow_evict)) {
                if (known_before) engine_.evict_pose(pgk); // a known pose that can no longer grow leaves whole
                pose_admit_memo_.set(pgk, gp::PoseAdmit::Demote);
                stats.gp_pose_demotes.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        if (!audit) {
            pose_batch_tiles_.clear();
            try {
                for (int32_t ty = t.ty0; ty < t.ty1; ++ty) {
                    for (int32_t tx = t.tx0; tx < t.tx1; ++tx) {
                        if (!sd.tile_occupied_at_lod(t.lod.k, tx, ty)) continue;
                        const gp::TileXY tile{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                        // Re-commit mode (Section 5.2): only missing tiles CSP rendered for this (content_gen, tile_write_seq).
                        if (only_missing && (engine_.pose_color_resident(sd, t.lod, tile) || !tile_src_.is_ensured(sd.stable_key, t.lod.k, tile))) continue;
                        pose_batch_tiles_.push_back(tile);
                    }
                }
            } catch (...) {
                return false;
            }
            const gp::PagePool::PoseBatchResult br = engine_.commit_pose_batch(sd, t.lod, pose_batch_tiles_.data(), pose_batch_tiles_.size(), allow_evict,
                [&](gp::TileXY tile, const uint32_t*& px, gp::TileReadMeta& meta, gp::ContentKey& ck) noexcept {
                    // I-POSE-NATIVE: a tile that is not clean at the ensured LOD stays Stale and is retried next frame.
                    px = pose_px_.data();
                    return tile_src_.read_pose_tile_after_ensure(sd, t.lod, tile, pose_px_.data(), meta, ck);
                });
            committed = br.committed;
            uniform   = br.uniform;
            if (br.failed) {
                // I-POSE-WHOLE (Section 4.3): a pose this call created left whole; the rest of the frame uses the plain
                // lazy path (the memo flips to Demote for this (content_gen, tile_write_seq)).
                if (!known_before && engine_.pose_known(pgk)) engine_.evict_pose(pgk);
                pose_admit_memo_.set(pgk, gp::PoseAdmit::Demote);
                if (br.rolled_back || !known_before) stats.gp_pose_rollbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (int32_t ty = t.ty0; audit && ty < t.ty1 && !mismatch; ++ty) {
            for (int32_t tx = t.tx0; tx < t.tx1; ++tx) {
                if (!sd.tile_occupied_at_lod(t.lod.k, tx, ty)) continue;
                const gp::TileXY tile{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                gp::TileReadMeta meta{};
                gp::ContentKey ck{};
                // I-POSE-NATIVE: a tile that is not clean at the ensured LOD stays Stale and is retried next frame.
                if (!tile_src_.read_pose_tile_after_ensure(sd, t.lod, tile, pose_px_.data(), meta, ck)) continue;
                if (audit) {
                    gp::ContentKey old{};
                    if (engine_.pose_content(sd, t.lod, tile, old)) {
                        ++compared;
                        if (old != ck) { mismatch = true; break; }
                    }
                    continue; // equal pixels: the resident page stays
                }
            }
        }
        if (audit) {
            try { pose_audited_.insert(sd.stable_key); } catch (...) {}
            pose_audit_periodic_ = false;
            if (mismatch) {
                stats.gp_pose_audit_bad.fetch_add(1, std::memory_order_relaxed);
                pose_salt_bump_pending_ = true;
                if (!pose_audit_logged_ && sandbox_log_) {
                    pose_audit_logged_ = true;
                    char buf[192]{};
                    std::snprintf(buf, sizeof(buf), "[E82-POSE] audit mismatch layer=%p lod=%u: pose salt bumped (all poses unreachable)",
                                  reinterpret_cast<void*>(sd.layer_ptr), static_cast<unsigned>(t.lod.k));
                    sandbox_log_(buf);
                }
            } else if (compared > 0u) {
                stats.gp_pose_audit_ok.fetch_add(1, std::memory_order_relaxed);
            }
        }
        stats.gp_pose_tiles_commit.fetch_add(committed, std::memory_order_relaxed);
        stats.gp_pose_tiles_uniform.fetch_add(uniform, std::memory_order_relaxed);
        return true;
    }

    void update_mask_materializer(void* view_layer_ren) noexcept {
        const bool ok = sandbox_.can_mask() && view_layer_ren != nullptr && has_composite_renderer(view_layer_ren);
        scene_reader_.set_mask_materializer_ok(ok);
        stats.gp_mask_renderer_ok.store(ok ? 1u : 0u, std::memory_order_relaxed);
    }

    void log_rejection_once(const char* src, const gp::Ineligible& in, uint32_t l_vis, uint32_t l_tot) noexcept {
        if (!sandbox_log_ || !in.any()) return;
        const uint64_t key = (in.first_layer ^ (static_cast<uint64_t>(in.feature_mask) << 3) ^
                              (static_cast<uint64_t>(in.reject_branch) << 48) ^
                              (static_cast<uint64_t>(in.reject_fmt_pack) << 17) ^
                              (static_cast<uint64_t>(in.reject_cz_pack) << 29));
        if (key == last_logged_rej_key_ || rej_log_count_ >= 16u) return;
        last_logged_rej_key_ = key;
        ++rej_log_count_;
        char buf[384]{};
        std::snprintf(buf, sizeof(buf),
            "[E82-REJ] src=%s rej=0x%X br=%u feat=%u d=%u layers=%u/%u flg=0x%07X cb50=0x%X is_fld=0x%X blend=%u fmt=0x%X cz=0x%X layer=%p",
            src, in.feature_mask, static_cast<unsigned>(in.reject_branch), static_cast<unsigned>(in.reject_feature),
            static_cast<unsigned>(in.reject_depth), l_vis, l_tot, in.reject_layer_flags,
            in.reject_cb50_rva, in.reject_is_fld, in.reject_blend, in.reject_fmt_pack, in.reject_cz_pack,
            reinterpret_cast<void*>(in.first_layer));
        sandbox_log_(buf);
    }

    void clear_lazy_session_state() noexcept {
        ahead_state_.reset();         // PR 4: materialize-ahead done-set / backoff never outlive the session
        ahead_cands_.clear();
        ahead_cands_.shrink_to_fit();
        tile_src_.clear_mat_state();
        mat_reqs_.clear();
        mat_reqs_.shrink_to_fit();
        proxy_reqs_.clear();          // PR 3B: transient staging never outlives the session (I-TEARDOWN)
        proxy_reqs_.shrink_to_fit();
        proxy_staging_.release();
        proxy_halo_ok_.clear();
    }

    // ------------------------------------------------------------------------
    // PR 3B: ProxyFx leaf layer effects (PagePool-first; CompositeLayerFx -> transient scratch -> PagePool)
    // ------------------------------------------------------------------------
    // Runs after the lazy materialize (final scene_scratch_, no CSP code in between). Every visible ProxyFx tile whose
    // TileIdentity(ProxyFx) is resident costs zero CSP calls; misses are rendered through CSP's own CompositeLayerFx
    // onto the sandbox scratch, read back, ReleaseTile()d and uploaded straight into PagePool. A miss left over (budget /
    // refusal) has no last pixels to show -> false (this paint is Stock; the rendered tiles stay resident for the next).
    // `out_latch`: true = a permanent refusal (fault / missing renderer / cb52 halo mismatch / refused callee): latch the
    // document to Stock like the lazy path; false = only a budget deferral (retry next paint, no latch).
    bool materialize_proxy_fx_for_paint(const CspSceneReader::ViewSnapshot& snap, const gp::ViewWindow& win,
                                        InteractiveMode req_mode, bool& out_latch) noexcept {
        (void)req_mode;
        out_latch = true;
        stats.gp_proxy_fx_layers_last.store(static_cast<uint32_t>(scene_scratch_.proxy_fx.size()), std::memory_order_relaxed);
        if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return false; }
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok || scene_scratch_.census || !engine_.is_ready()) {
            stats.gp_mat_refusals_total.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        LARGE_INTEGER qf{}, q0{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        const int64_t fq = (qf.QuadPart > 0) ? qf.QuadPart : 10000000LL;
        auto now_us = [&]() noexcept -> uint64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
            return static_cast<uint64_t>(((q.QuadPart - q0.QuadPart) * 1000000LL) / fq);
        };
        gp::ProxyFxStats st{};
        try {
            gp::collect_proxy_fx_reqs(scene_scratch_, surf_scratch_, win,
                [&](const gp::SurfaceDesc& sd, gp::Lod l, gp::TileXY t, gp::TileIdentity& id) noexcept {
                    return tile_src_.peek_color_identity(sd, l, t, id);
                },
                [&](const gp::SurfaceDesc& sd, gp::Lod l, gp::TileXY t, const gp::TileIdentity& id) noexcept {
                    return engine_.proxy_color_resident(sd, l, t, id);
                },
                proxy_reqs_, st);
        } catch (...) {
            return false;
        }
        stats.gp_proxy_fx_hits_total.fetch_add(st.hits, std::memory_order_relaxed);
        for (const gp::ProxyFxLayerRef& r : scene_scratch_.proxy_fx) {
            if (proxy_halo_bad_.count(r.fx_key) != 0u) return false; // cb52 reported a wider halo than the key covers (latch)
        }
        if (proxy_reqs_.empty()) return true; // PagePool-first: every visible effect tile resident -> 0 CSP calls
        void* renderer = has_composite_renderer(snap.layer_ren) ? snap.layer_ren : nullptr;
        // Same one-shot policy as the lazy PanZoom path: warm the visible window in one pass where possible.
        const uint32_t budget_ms = std::max<uint32_t>(std::max<uint32_t>(1u, mat_budget_ms_cfg_), 80u);
        gp::run_proxy_fx_materialize(*tok, scene_scratch_, surf_scratch_, std::span<const gp::ProxyFxReq>(proxy_reqs_),
            sandbox_, renderer, proxy_staging_, budget_ms * 1000u,
            [&](const gp::SurfaceDesc& sd, gp::Lod l, gp::TileXY t, const gp::TileReadMeta& m, const uint32_t* px) noexcept {
                return engine_.commit_proxy_color_tile(sd, l, t, m, px);
            },
            now_us, st);
        stats.gp_proxy_fx_tiles_total.fetch_add(st.committed, std::memory_order_relaxed);
        stats.gp_proxy_fx_rerenders_total.fetch_add(st.rerenders, std::memory_order_relaxed);
        stats.gp_proxy_fx_us_last.store(st.elapsed_us, std::memory_order_relaxed);
        stats.gp_proxy_scratch_tiles_live.store(sandbox_.fx_scratch_tiles_live(), std::memory_order_relaxed);
        stats.gp_proxy_fx_deferred_total.fetch_add(st.deferred, std::memory_order_relaxed);
        stats.gp_mat_calls_total.fetch_add(st.rendered, std::memory_order_relaxed);
        log_proxy_fx_pass(st);
        if (st.faulted) { on_sandbox_tripped(); return false; }
        if (st.committed > 0u && !verify_proxy_halos(*tok)) return false;
        if (st.committed > 0u) {
            engine_.invalidate_frame_cache(); // new pages under unchanged frame keys must re-composite
            invalidate_same_frame_reuse();
        }
        if (st.refused) return false;      // latch: the callee path is unavailable for this document
        out_latch = false;                 // budget deferral only: the rendered tiles are resident, retry next paint
        return st.deferred == 0u;
    }

    // Gate G5B halo cross-check: once per effect key per session (after its caches exist, i.e. after a render), CSP's own
    // cb52 affected rect of one rendered tile must not exceed the conservative fx_halo_px() the identity / occupancy
    // used; otherwise that key is forced Stock for the session (logged) — a neighbour edit could be missed.
    bool verify_proxy_halos(const gp::UiThreadToken& ui) noexcept {
        for (const gp::ProxyFxLayerRef& r : scene_scratch_.proxy_fx) {
            if (proxy_halo_ok_.count(r.fx_key) != 0u || proxy_halo_bad_.count(r.fx_key) != 0u) continue;
            const gp::SurfaceDesc* sd = surf_scratch_.get(r.fx);
            const gp::ProxyFxReq* q = nullptr;
            for (const gp::ProxyFxReq& x : proxy_reqs_) { if (x.sid == r.fx) { q = &x; break; } }
            if (!sd || !q) continue;
            int32_t in4[4]{}, out4[4]{};
            if (!gp::proxy_fx_tile_rect(scene_scratch_.canvas_w, scene_scratch_.canvas_h, q->lod, q->tile, in4)) continue;
            const gp::CspSandbox::Status s = sandbox_.fx_affected_rect(ui, r.layer_ptr, r.layer_ctrl, in4, q->lod.k, out4);
            if (s == gp::CspSandbox::Status::Faulted) { on_sandbox_tripped(); return false; }
            if (s != gp::CspSandbox::Status::Ok) continue; // cb52 unbound: the formula stays the (conservative) source
            const int32_t infl = std::max(std::max(in4[0] - out4[0], in4[1] - out4[1]), std::max(out4[2] - in4[2], out4[3] - in4[3]));
            try {
                if (infl > sd->fx_halo[q->lod.k]) {
                    proxy_halo_bad_.insert(r.fx_key);
                    if (sandbox_log_) {
                        char buf[200]{};
                        std::snprintf(buf, sizeof(buf), "[E82-PROXYFX] cb52 halo %d px > formula %d px at lod %u -> layer %p Stock",
                                      infl, static_cast<int>(sd->fx_halo[q->lod.k]), static_cast<unsigned>(q->lod.k),
                                      reinterpret_cast<void*>(r.layer_ptr));
                        sandbox_log_(buf);
                    }
                    return false;
                }
                proxy_halo_ok_.insert(r.fx_key);
            } catch (...) {
                return false;
            }
        }
        return true;
    }

    // Stats log line (the module-local telemetry is not part of the Gen-0 TurboStats ABI): rate-limited E82 log.
    void log_proxy_fx_pass(const gp::ProxyFxStats& st) noexcept {
        if (!sandbox_log_ || (st.rendered == 0u && st.deferred == 0u)) return;
        const uint64_t now = GetTickCount64();
        if (proxy_log_count_ >= 64u || (now - proxy_log_ms_) < 2000u) return;
        proxy_log_ms_ = now;
        ++proxy_log_count_;
        char buf[320]{};
        std::snprintf(buf, sizeof(buf),
            "[E82-PROXYFX] layers=%u cand=%u hits=%u empty=%u reqs=%u rendered=%u committed=%u deferred=%u rerenders=%u "
            "us=%u scratch_live=%u tiles_total=%llu rerenders_total=%llu refused=%u",
            static_cast<unsigned>(scene_scratch_.proxy_fx.size()), st.candidates, st.hits, st.empty, st.reqs, st.rendered,
            st.committed, st.deferred, st.rerenders, st.elapsed_us, sandbox_.fx_scratch_tiles_live(),
            static_cast<unsigned long long>(stats.gp_proxy_fx_tiles_total.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(stats.gp_proxy_fx_rerenders_total.load(std::memory_order_relaxed)),
            st.refused ? 1u : 0u);
        sandbox_log_(buf);
    }

    // PR 2A: UI-thread LUT resolve of every AdjustLut layer of `sc` (probe -> recheck / bake -> LutBank slot).
    // False -> `sc` is ineligible (kIneligCorrectionLayer) and the frame goes Stock.
    bool resolve_adjust_for(gp::FrameScene& sc) noexcept {
        if (sc.adjust_count == 0u) { sc.adjust_hash = 0ULL; return true; }
        stats.gp_lut_layers_last.store(sc.adjust_count, std::memory_order_relaxed);
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok || sc.census || !engine_.is_ready()) {
            sc.ineligible.feature_mask |= gp::kIneligCorrectionLayer;
            sc.ineligible.reject_branch = 10u;
            stats.gp_lut_uncertified_total.fetch_add(sc.adjust_count, std::memory_order_relaxed);
            return false;
        }
        LARGE_INTEGER q0{}, q1{}, qf{};
        QueryPerformanceCounter(&q0);
        engine_.lut_bank().begin_frame(++lut_frame_no_);
        engine_.lut3d_bank().begin_frame(lut_frame_no_); // PR 2B
        auto probe = [&](uintptr_t layer, uintptr_t ctrl, const uint32_t* in, uint32_t* out, uint32_t n, uint32_t fill) noexcept -> bool {
            return sandbox_.probe_cb20(*tok, layer, ctrl, in, out, n, fill) == gp::CspSandbox::Status::Ok;
        };
        gp::AdjustResolveStats rs{};
        bool ok = false;
        try {
            ok = gp::resolve_adjust_luts(sc, engine_.lut_bank(), &engine_.lut3d_bank(), scene_reader_.policy(), adjust_cache_, probe, rs);
        } catch (...) {
            ok = false;
            sc.ineligible.feature_mask |= gp::kIneligCorrectionLayer;
        }
        QueryPerformanceCounter(&q1);
        QueryPerformanceFrequency(&qf);
        if (qf.QuadPart > 0) {
            stats.gp_lut_probe_us_last.store(static_cast<uint64_t>(((q1.QuadPart - q0.QuadPart) * 1000000LL) / qf.QuadPart),
                                             std::memory_order_relaxed);
        }
        stats.gp_lut_bakes_total.fetch_add(rs.bakes, std::memory_order_relaxed);
        stats.gp_lut_rebakes_total.fetch_add(rs.rebakes, std::memory_order_relaxed);
        stats.gp_lut_rechecks_total.fetch_add(rs.rechecks, std::memory_order_relaxed);
        stats.gp_lut_uncertified_total.fetch_add(rs.uncertified, std::memory_order_relaxed);
        stats.gp_lut_slots_live.store(engine_.lut_bank().live_slots(), std::memory_order_relaxed);
        stats.gp_lut3d_bakes_total.fetch_add(rs.lut3d_bakes, std::memory_order_relaxed);
        stats.gp_lut3d_uncert_total.fetch_add(rs.lut3d_uncertified, std::memory_order_relaxed);
        stats.gp_lut3d_layers_last.store(rs.lut3d_lowered, std::memory_order_relaxed);
        stats.gp_lut3d_slots_live.store(engine_.lut3d_bank().live_slots(), std::memory_order_relaxed);
        if (rs.uncertified > 0u) stats.gp_lut_last_reject.store(static_cast<uint32_t>(rs.first_reject), std::memory_order_relaxed);
        if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return false; } // I-SEH-LATCH
        return ok;
    }

    // PR 2A I-LUT-EXACT-INVAL for frames that are not rebuilt (Same-Frame Reuse / pre-plan): one exact ramp +
    // sentinel probe per correction layer; keeps the referenced LutBank slots alive. False = re-render.
    bool recheck_adjust_for(const gp::FrameScene& sc) noexcept {
        if (sc.adjust_count == 0u) return true;
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok || gp::CspSandbox::tripped()) return false;
        auto probe = [&](uintptr_t layer, uintptr_t ctrl, const uint32_t* in, uint32_t* out, uint32_t n, uint32_t fill) noexcept -> bool {
            return sandbox_.probe_cb20(*tok, layer, ctrl, in, out, n, fill) == gp::CspSandbox::Status::Ok;
        };
        uint32_t n = 0u;
        const bool ok = gp::recheck_adjust_luts(sc, adjust_cache_, probe, n);
        stats.gp_lut_rechecks_total.fetch_add(n, std::memory_order_relaxed);
        if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return false; }
        if (ok) {
            for (const gp::LayerState& l : sc.layers) {
                if (l.kind != gp::NodeKind::AdjustLut) continue;
                const uint32_t s = l.adjust.is_3d() ? engine_.lut3d_bank().touch(l.adjust.content_hash)
                                                    : engine_.lut_bank().touch(l.adjust.content_hash);
                if (s != l.adjust.slot) return false;
            }
        }
        return ok;
    }

    void snapshot_adjust_layers(const gp::FrameScene& sc) noexcept {
        last_adjust_scene_.layers.clear();
        last_adjust_scene_.adjust_count = 0u;
        if (sc.adjust_count == 0u) return;
        try {
            for (const gp::LayerState& l : sc.layers) {
                if (l.kind == gp::NodeKind::AdjustLut) last_adjust_scene_.layers.push_back(l);
            }
        } catch (...) {
            last_adjust_scene_.layers.clear();
        }
        last_adjust_scene_.adjust_count = static_cast<uint32_t>(last_adjust_scene_.layers.size());
    }

    // PR 2B: policy used for proof decisions (scene reader holds the live, kill-mask aware policy).
    const gp::FeaturePolicy& policy_for_proof() const noexcept { return scene_reader_.policy(); }

    // PR 2B: one budgeted UI-thread step of the proof LUT bake for the live PWRender proof key (Gate G5 §1/§5).
    // Never calls CSP when the feature is killed, the sandbox tripped, the converter has unsettled dirty flags,
    // or the key is unavailable. A certified / uncertified result is cached per key (no re-bake every paint).
    gp::ProofVerdict step_proof_bake(const CspSceneReader::ViewSnapshot::ProofFacts& pf) noexcept {
        if (policy_for_proof().effective(gp::FeatureId::ColorProofView) == gp::Rung::Stock) return gp::ProofVerdict::Unsupported;
        if (pf.key == 0ULL || !sandbox_.can_proof()) return gp::ProofVerdict::ProbeFailed;
        if (!pf.settled) return gp::ProofVerdict::NotSettled;
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok) return gp::ProofVerdict::ProbeFailed;
        if (proof_baker_.key() != pf.key || proof_baker_.state() == gp::ProofBaker::State::Idle) {
            if (proof_baker_.key() != 0ULL) stats.gp_proof_rebakes_total.fetch_add(1, std::memory_order_relaxed);
            try { proof_baker_.begin(pf.key); } catch (...) { proof_baker_.reset(); return gp::ProofVerdict::ProbeFailed; }
            stats.gp_proof_bakes_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (proof_baker_.busy()) {
            struct Ctx { gp::CspSandbox* sb; const gp::UiThreadToken* ui; uintptr_t conv; uintptr_t ctrl; } ctx{ &sandbox_, &*tok, pf.conv, pf.conv_ctrl };
            const gp::ProofConvertFn fn = [](void* c, const uint32_t* in, uint32_t* out, uint32_t n) noexcept -> bool {
                auto* x = static_cast<Ctx*>(c);
                return x->sb->proof_convert(*x->ui, x->conv, x->ctrl, in, out, n) == gp::CspSandbox::Status::Ok;
            };
            LARGE_INTEGER f{}, q0{}, q1{};
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&q0);
            const int64_t fq = (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
            auto now_us = [&]() noexcept -> uint64_t {
                LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
                return static_cast<uint64_t>(((q.QuadPart - q0.QuadPart) * 1000000LL) / fq);
            };
            const uint32_t budget_us = std::max<uint32_t>(1u, mat_budget_ms_cfg_) * 1000u;
            gp::ProofBaker::State st = gp::ProofBaker::State::Failed;
            try { st = proof_baker_.step(fn, &ctx, budget_us, now_us); } catch (...) { st = gp::ProofBaker::State::Failed; }
            QueryPerformanceCounter(&q1);
            stats.gp_proof_probe_us_last.store(static_cast<uint64_t>(((q1.QuadPart - q0.QuadPart) * 1000000LL) / fq), std::memory_order_relaxed);
            if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return gp::ProofVerdict::ProbeFailed; }
            if (st == gp::ProofBaker::State::Uncertified) {
                stats.gp_proof_uncert_total.fetch_add(1, std::memory_order_relaxed);
                stats.gp_proof_max_err.store(proof_baker_.cert().max_err_lsb, std::memory_order_relaxed);
            } else if (st == gp::ProofBaker::State::Ready) {
                stats.gp_proof_max_err.store(proof_baker_.cert().max_err_lsb, std::memory_order_relaxed);
            }
        }
        switch (proof_baker_.state()) {
            case gp::ProofBaker::State::Ready:       return gp::ProofVerdict::Ready;
            case gp::ProofBaker::State::Uncertified: return gp::ProofVerdict::Uncertified;
            case gp::ProofBaker::State::Failed:      return gp::ProofVerdict::ProbeFailed;
            default:                                 return gp::ProofVerdict::Baking;
        }
    }

    // PR 2B: make the certified proof LUT resident for this GPU frame: exact 125-node sentinel recheck against
    // the live converter (I-LUT-EXACT-INVAL; a mismatch restarts the bake), then upload into the engine's
    // VramCat::Lut proof slot (only when the content hash changed). Ready only if vp_ps_'s proof variant exists.
    gp::ProofVerdict use_proof_lut(const CspSceneReader::ViewSnapshot::ProofFacts& pf, gp::ProofVerdict v,
                                   D3D11FlipPresenter& presenter) noexcept {
        if (v != gp::ProofVerdict::Ready) return v;
        if (!presenter.proof_ps_ready() || !engine_.proof_available()) return gp::ProofVerdict::Unsupported;
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok || proof_baker_.key() != pf.key) return gp::ProofVerdict::ProbeFailed;
        struct Ctx { gp::CspSandbox* sb; const gp::UiThreadToken* ui; uintptr_t conv; uintptr_t ctrl; } ctx{ &sandbox_, &*tok, pf.conv, pf.conv_ctrl };
        const gp::ProofConvertFn fn = [](void* c, const uint32_t* in, uint32_t* out, uint32_t n) noexcept -> bool {
            auto* x = static_cast<Ctx*>(c);
            return x->sb->proof_convert(*x->ui, x->conv, x->ctrl, in, out, n) == gp::CspSandbox::Status::Ok;
        };
        bool same = false;
        try { same = proof_baker_.recheck(fn, &ctx); } catch (...) { same = false; }
        if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return gp::ProofVerdict::ProbeFailed; }
        if (!same) {
            proof_baker_.reset(); // converter changed under the same key: re-bake from scratch next paint
            stats.gp_proof_rebakes_total.fetch_add(1, std::memory_order_relaxed);
            return gp::ProofVerdict::Baking;
        }
        const std::vector<uint32_t>& nodes = proof_baker_.nodes();
        if (nodes.size() != gp::ProofBaker::kNodes ||
            !engine_.upload_proof_lut(nodes.data(), gp::ProofBaker::kN, proof_baker_.cert().content_hash)) {
            return gp::ProofVerdict::ProbeFailed;
        }
        return gp::ProofVerdict::Ready;
    }

    void release_adjust_session_state() noexcept {
        if (const auto tok = gp::try_ui_token(ui_tid_)) sandbox_.release_scratch(*tok);
        adjust_cache_.clear();
        last_adjust_scene_ = gp::FrameScene{};
        last_rendered_adjust_h_ = 0ULL;
    }

    void on_sandbox_tripped() noexcept {
        stats.gp_sandbox_tripped.store(1u, std::memory_order_relaxed);
        const gp::FeaturePolicy pol = gp::FeaturePolicy::current_default(feature_mask_cfg_, true);
        wait_and_cancel_preplan();
        scene_reader_.set_policy(pol); // every Rung::Lazy feature -> Stock for the rest of the process
        scene_reader_.clear_surface_cache();
        invalidate_same_frame_reuse();
        engine_.invalidate_frame_cache();
        clear_lazy_session_state();
        bump_pose_salt(); // E82 pose cache
    }

    // Runs right after this paint's build_scene (no CSP code ran in between, so every layer handle in
    // scene_scratch_ is alive): collects Stale visible lazy tiles, materializes them through CspSandbox
    // within gpu_playback_mat_budget_ms (>= 1 coalesced call), then invalidates everything the callee may
    // have rewritten and rebuilds the scene from fresh TileEntry tables. Returns false -> Stock frame.
    bool materialize_lazy_for_paint(const CspSceneReader::ViewSnapshot& snap, const gp::ViewWindow& win,
                                    uint64_t content_gen, uint64_t tile_write_seq,
                                    InteractiveMode req_mode = InteractiveMode::Playback,
                                    bool pan_input_active = false, bool* out_latch_doc = nullptr) noexcept {
        stats.gp_lazy_frames.fetch_add(1, std::memory_order_relaxed);
        stats.gp_lazy_layers_last.store(static_cast<uint32_t>(scene_scratch_.lazy.size()), std::memory_order_relaxed);
        if (gp::CspSandbox::tripped()) { on_sandbox_tripped(); return false; }
        const auto tok = gp::try_ui_token(ui_tid_);
        // I-MAT-INVAL: epoch bumps only take effect while the epoch table is armed (extra_users > 0).
        const bool epochs_armed = epoch_tbl_ && epoch_tbl_->extra_users.load(std::memory_order_relaxed) > 0;
        if (!tok || !epochs_armed || scene_scratch_.census) {
            stats.gp_mat_refusals_total.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        tile_src_.begin_mat_frame(content_gen, tile_write_seq);
        // E82 pose cache: an audit target (if any) is forced Stale for this paint only.
        struct PoseAuditScope {
            CspTileDataSource& src; uint64_t& cur;
            ~PoseAuditScope() noexcept { src.set_pose_audit(0ULL); cur = 0ULL; }
        } pose_audit_scope{ tile_src_, pose_audit_cur_ };
        pose_audit_cur_ = pick_pose_audit_target(scene_scratch_, surf_scratch_, win);
        tile_src_.set_pose_audit(pose_audit_cur_);
        // E82 canonical 3D (Section 3.6 step 3): canonical strips run first and are never deferred by the budget; their
        // time counts against the budget of the other batches. A canonical Stock frame never latches the document.
        uint32_t canon_us = 0u;
        if (!scene_scratch_.canon.empty()) {
            const gp::CanonFrameResult cr = run_canon_strips(*tok, win, canon_us);
            if (cr == gp::CanonFrameResult::Faulted) { on_sandbox_tripped(); return false; }
            if (cr == gp::CanonFrameResult::Stock) {
                if (out_latch_doc) *out_latch_doc = false;
                return false;
            }
        }
        // Pillar 3 (Section 5.2): repair ensured + clean pose tiles without OpenGL before asking for new ones.
        recommit_ensured_pose_tiles(win);
        gp::collect_lazy_reqs(scene_scratch_, surf_scratch_, win, tile_src_, mat_reqs_);
        // Section 4.6 step 2: remember each pose surface's key before EnsureRendered (key-drift check).
        pose_before_.clear();
        uint32_t pose_reqs = 0u;
        for (const gp::MaterializeReq& r : mat_reqs_) {
            const gp::SurfaceDesc* sd = surf_scratch_.get(r.sid);
            if (!sd || !sd->is_pose_keyed()) continue;
            ++pose_reqs;
            bool seen = false;
            for (const auto& pb : pose_before_) { if (pb.first == sd->stable_key) { seen = true; break; } }
            if (!seen) {
                try {
                    pose_before_.emplace_back(sd->stable_key, sd->pose_key);
                } catch (...) {
                    return false;
                }
            }
        }
        if (mat_reqs_.empty()) {
            // Section 4.6 step 1 (hot path): no CSP call, no second build_scene, no invalidate_frame_cache(),
            // no invalidate_same_frame_reuse().
            stats.gp_lazy_clean_frames.fetch_add(1, std::memory_order_relaxed); // clean fast path: 0 CSP calls
            note_pose_frame(scene_scratch_, surf_scratch_, win, /*missed=*/false, 0u, 0u);
            return true;
        }
        CspTileDataSource::MatContext mc{};
        mc.sandbox       = &sandbox_;
        mc.scene         = &scene_scratch_;
        mc.surfaces      = &surf_scratch_;
        mc.mask_renderer = has_composite_renderer(snap.layer_ren) ? snap.layer_ren : nullptr;
        const uint32_t budget_ms = (mat_budget_override_ms_ != 0u) ? mat_budget_override_ms_ : compute_lazy_mat_budget_ms(
            mat_budget_ms_cfg_,
            req_mode == InteractiveMode::PanZoom,
            req_mode == InteractiveMode::Scrub,
            win.lod.k,
            pan_input_active);
        const uint32_t budget_us_all = budget_ms * 1000u;
        mc.budget_us     = (canon_us >= budget_us_all) ? 0u : (budget_us_all - canon_us); // >= 1 batch always runs
        tile_src_.set_mat_context(mc);
        const gp::MaterializeResult res = tile_src_.materialize(*tok, std::span<const gp::MaterializeReq>(mat_reqs_));
        tile_src_.set_mat_context(CspTileDataSource::MatContext{});
        stats.gp_mat_tiles_total.fetch_add(res.tiles_done, std::memory_order_relaxed);
        stats.gp_mat_deferred_total.fetch_add(res.tiles_deferred, std::memory_order_relaxed);
        stats.gp_mat_us_last.store(res.elapsed_us, std::memory_order_relaxed);
        last_frame_mat_deferred_ = res.tiles_deferred; // PR 4 materialize-ahead gate
        last_frame_mat_us_       = res.elapsed_us;
        stats.gp_mat_calls_total.fetch_add(res.calls, std::memory_order_relaxed);
        if (res.faulted) { on_sandbox_tripped(); return false; }
        if (res.refused) {
            stats.gp_mat_refusals_total.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (res.touched.empty()) { // everything deferred: Stale tiles show last pixels, frame inexact
            note_pose_frame(scene_scratch_, surf_scratch_, win, /*missed=*/pose_reqs != 0u, 0u, pose_reqs);
            return true;
        }

        // I-MAT-INVAL: evict touched surfaces from surface_cache_, record exact (key, lod, rect) ensured
        // coverage, rebuild the scene from fresh TileEntry tables, and bump touched entry epochs.
        for (const auto& t : res.touched) {
            scene_reader_.evict_surface_cache_key(t.stable_key);
            tile_src_.mark_ensured(t.stable_key, t.lod.k, t.tx0, t.ty0, t.tx1, t.ty1);
        }
        uint32_t l_tot = 0u, l_vis = 0u;
        if (!scene_reader_.build_scene(snap.canvas_model, snap.root_layer, snap.layer_ren,
                                       snap.canvas_w, snap.canvas_h, snap.hide_draft, /*census_all_cels=*/false,
                                       scene_scratch_, surf_scratch_, l_tot, l_vis, tile_write_seq, nullptr, content_gen)) {
            stats.last_reject_mask.store(scene_scratch_.ineligible.feature_mask, std::memory_order_relaxed);
            return false;
        }
        uint64_t bumps = 0u;
        bool need_full_frame_inval = false;
        for (const auto& t : res.touched) {
            const auto pbit = std::find_if(pose_before_.begin(), pose_before_.end(),
                                           [&](const std::pair<uint64_t, uint64_t>& pb) { return pb.first == t.stable_key; });
            auto it = surf_scratch_.by_key.find(t.stable_key);
            if (pbit != pose_before_.end()) {
                // E82 pose cache (Section 4.6 steps 4-6): commit the pose pages; no frame-key invalidation and no
                // same-frame-reuse invalidation for a pose surface (its pages are found by key; frame keys follow the
                // page refs). The TileEntry epochs are still bumped (pose identities hold no epoch, so this costs no
                // pose hit) so a cel-path page of the same cache uploaded before this EnsureRendered can never be
                // reused if the layer later leaves the pose path (live-edit bypass / setting off) in this content_gen.
                const gp::SurfaceDesc* psd = (it != surf_scratch_.by_key.end()) ? surf_scratch_.get(it->second) : nullptr;
                if (psd) {
                    (void)commit_pose_touched(*psd, t, pbit->second);
                    stats.gp_mat_epoch_bumps.fetch_add(CspTileDataSource::bump_touched_epochs(*psd, t, epoch_tbl_), std::memory_order_relaxed);
                } else {
                    stats.gp_pose_key_drift.fetch_add(1, std::memory_order_relaxed);
                    pose_salt_bump_pending_ = true;
                }
                continue;
            }
            if (it == surf_scratch_.by_key.end()) {
                need_full_frame_inval = true;
                continue;
            }
            const gp::SurfaceDesc* sd = surf_scratch_.get(it->second);
            if (!sd) {
                need_full_frame_inval = true;
                continue;
            }
            const uint64_t layer_bumps = CspTileDataSource::bump_touched_epochs(*sd, t, epoch_tbl_);
            bumps += layer_bumps;
            if (layer_bumps == 0u) continue;
            // A full-canvas lazy (3D) layer only rewrote the touched tiles (bump_touched_epochs is just as local), so its
            // frame keys are invalidated per touched tile like any lazy layer; masks still invalidate the whole window.
            if (sd->is_mask) {
                need_full_frame_inval = true;
            } else {
                bool any_xform = false;
                for (const gp::LayerState& ls : scene_scratch_.layers) {
                    if (ls.color == it->second &&
                        (ls.flags & (gp::kNodeHasAffine | gp::kNodeHasHomography)) != 0u) {
                        any_xform = true;
                        break;
                    }
                }
                if (any_xform) {
                    need_full_frame_inval = true;
                } else {
                    const int32_t ox_lod = gp::floor_div_pow2(sd->lazy_ox, t.lod.k);
                    const int32_t oy_lod = gp::floor_div_pow2(sd->lazy_oy, t.lod.k);
                    const int32_t px0 = t.tx0 * gp::kTileSize + ox_lod;
                    const int32_t py0 = t.ty0 * gp::kTileSize + oy_lod;
                    const int32_t px1 = t.tx1 * gp::kTileSize + ox_lod;
                    const int32_t py1 = t.ty1 * gp::kTileSize + oy_lod;
                    const int32_t ctx0 = gp::floor_div_pow2(px0, 8u);
                    const int32_t cty0 = gp::floor_div_pow2(py0, 8u);
                    const int32_t ctx1 = gp::floor_div_pow2(px1 + gp::kTileSize - 1, 8u);
                    const int32_t cty1 = gp::floor_div_pow2(py1 + gp::kTileSize - 1, 8u);
                    engine_.invalidate_frame_tiles(t.lod, ctx0, cty0, ctx1, cty1);
                }
            }
        }
        stats.gp_mat_epoch_bumps.fetch_add(bumps, std::memory_order_relaxed);
        if (need_full_frame_inval) {
            engine_.invalidate_frame_cache();  // affected frame_keys_
        }
        if (bumps > 0u || need_full_frame_inval) {
            invalidate_same_frame_reuse();
        }
        note_pose_frame(scene_scratch_, surf_scratch_, win, /*missed=*/pose_reqs != 0u, 0u, pose_reqs);
        if (pose_salt_bump_pending_) { // key drift / audit mismatch: every current pose key becomes unreachable
            pose_salt_bump_pending_ = false;
            bump_pose_salt();
            engine_.invalidate_frame_cache();
            invalidate_same_frame_reuse();
            // The scene built above still names the pose pages just proven wrong: Stock draws this one paint, and the
            // next one builds fresh keys.
            if (out_latch_doc) *out_latch_doc = false;
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // E82 Pillar 3 (canonical design Section 5.2): re-commit ensured + clean pose tiles without OpenGL.
    // ------------------------------------------------------------------------
    void recommit_ensured_pose_tiles(const gp::ViewWindow& win) noexcept {
        if (!engine_.is_ready()) return;
        for (const gp::LazyLayerRef& lz : scene_scratch_.lazy) {
            const gp::SurfaceDesc* sd = surf_scratch_.get(lz.color);
            if (!sd || !sd->is_pose_keyed() || (pose_audit_cur_ != 0ULL && sd->stable_key == pose_audit_cur_)) continue;
            int32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            if (!collect_recommit_tiles(*sd, win, tile_src_,
                    [this](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) noexcept { return engine_.pose_color_resident(s, l, t); },
                    bx0, by0, bx1, by1)) {
                continue;
            }
            const uint64_t before = stats.gp_pose_tiles_commit.load(std::memory_order_relaxed);
            const gp::MaterializeResult::Touched t{ lz.color, sd->stable_key, win.lod, bx0, by0, bx1, by1 };
            (void)commit_pose_touched(*sd, t, sd->pose_key, /*only_missing=*/true);
            const uint64_t after = stats.gp_pose_tiles_commit.load(std::memory_order_relaxed);
            if (after > before) stats.gp_pose_recommits.fetch_add(after - before, std::memory_order_relaxed);
        }
    }

    // ------------------------------------------------------------------------
    // E82 canonical 3D (canonical design Section 3): CSP side of the strip driver (CspSandbox + CspTileDataSource).
    // ------------------------------------------------------------------------
    struct CanonBackendImpl final : public gp::CanonBackend {
        GpuPlaybackController&   c;
        const gp::UiThreadToken& ui;
        CanonBackendImpl(GpuPlaybackController& cc, const gp::UiThreadToken& u) noexcept : c(cc), ui(u) {}
        const gp::SurfaceDesc* real(const gp::CanonLayerRef& ref) const noexcept { return c.surf_scratch_.get(ref.real); }
        // Canvas rect EnsureRendered takes for a cache tile rect, and the cache tiles that rect touches (padding included).
        bool tile_span(const gp::CanonLayerRef& ref, const gp::CanonTileRect& r, int32_t rect[4], gp::CanonTileRect& span) const noexcept {
            const gp::SurfaceDesc* sd = real(ref);
            if (!sd) return false;
            gp::MatBatch b{};
            b.sid = ref.real; b.lod = gp::Lod{ ref.lod_k };
            b.tx0 = r.tx0; b.ty0 = r.ty0; b.tx1 = r.tx1; b.ty1 = r.ty1; b.tiles = r.tiles();
            if (!gp::mat_batch_canvas_rect(*sd, b, c.scene_scratch_.canvas_w, c.scene_scratch_.canvas_h, rect)) return false;
            const int32_t ox = gp::floor_div_pow2(sd->lazy_ox, ref.lod_k), oy = gp::floor_div_pow2(sd->lazy_oy, ref.lod_k);
            span.tx0 = gp::floor_div_pow2(rect[0] - ox, 8);     span.ty0 = gp::floor_div_pow2(rect[1] - oy, 8);
            span.tx1 = gp::floor_div_pow2(rect[2] - 1 - ox, 8) + 1; span.ty1 = gp::floor_div_pow2(rect[3] - 1 - oy, 8) + 1;
            return true;
        }
        bool can_invalidate() const noexcept override { return c.sandbox_.can_invalidate(); }
        bool invalidate_rect(const gp::CanonLayerRef& ref, const gp::CanonTileRect& r) noexcept override {
            const gp::SurfaceDesc* sd = real(ref);
            if (!sd || ref.lod_k >= sd->num_levels || !sd->levels[ref.lod_k].offscreen) return false;
            int32_t rect[4]{};
            gp::CanonTileRect span = r;
            if (!tile_span(ref, r, rect, span)) span = r;
            return c.sandbox_.invalidate_tiles(ui, sd->levels[ref.lod_k].offscreen, span.tx0, span.ty0, span.tx1, span.ty1) ==
                   gp::CspSandbox::Status::Ok;
        }
        gp::CspSandbox::Status render_rect(const gp::CanonLayerRef& ref, const gp::CanonTileRect& r, bool snapped,
                                           double off_x, double off_y, uint32_t& out_calls) noexcept override {
            out_calls = 0u;
            const gp::SurfaceDesc* sd = real(ref);
            int32_t rect[4]{};
            gp::CanonTileRect span{};
            if (!sd || !tile_span(ref, r, rect, span)) return gp::CspSandbox::Status::Refused;
            if (snapped) return c.ensure_rendered_snapped(ui, *sd, rect, ref.lod_k, off_x, off_y, out_calls);
            pose3d::CanonRenderScope canon_render; // Engine 51 never caches / LZ4-packs tiles CanonDriver packs itself
            return c.sandbox_.ensure_rendered(ui, sd->layer_ptr, sd->layer_ctrl, rect, ref.lod_k);
        }
        bool refresh(const gp::CanonLayerRef& ref) noexcept override {
            gp::SurfaceDesc* sd = c.surf_scratch_.get_mut(ref.real);
            return sd && c.scene_reader_.refresh_lazy_levels(*sd);
        }
        bool read_tile(const gp::CanonLayerRef& ref, gp::TileXY t, uint32_t* px, bool& out_opaque) noexcept override {
            out_opaque = false;
            const gp::SurfaceDesc* sd = real(ref);
            if (!sd) return false;
            gp::TileReadMeta m{};
            const bool ok = c.tile_src_.read_lazy_tile_after_ensure(*sd, gp::Lod{ ref.lod_k }, t, px, m, nullptr, false);
            out_opaque = m.all_opaque;
            return ok;
        }
        bool tile_clean(const gp::CanonLayerRef& ref, gp::TileXY t) noexcept override {
            const gp::SurfaceDesc* sd = real(ref);
            return sd && c.tile_src_.native_tile_clean(*sd, ref.lod_k, t);
        }
        void invalidate_all(uintptr_t layer_ptr, uintptr_t layer_ctrl, uint64_t real_key) noexcept override {
            gp::SurfaceDesc tmp{};
            if (!c.scene_reader_.read_real_cache_levels(layer_ptr, layer_ctrl, real_key, tmp)) return;
            for (uint32_t j = 0u; j < tmp.num_levels; ++j) {
                const gp::SurfaceLevelInfo& li = tmp.levels[j];
                if (!li.offscreen || li.tiles_x <= 0 || li.tiles_y <= 0) continue;
                (void)c.sandbox_.invalidate_tiles(ui, li.offscreen, 0, 0, li.tiles_x, li.tiles_y);
            }
        }
    };

    // Section 3.4: one phase-locked EnsureRendered of the real cache. (off_x, off_y) = sign * (-r) in destination px of
    // level lod_k, added to the 3D camera translation (Cam3DExtract2DSimilarity out->tx / out->ty) for this layer's
    // Render3DToOffscreen call only (pose3d::t_canon_snap); offset_xy and dst_rect stay untouched. out_calls == 1 only
    // when exactly one Render3D call of the layer ran with its camera shifted once; with no shift (seam not installed,
    // render_id != 0, a non-similarity camera) the pixels are true-phase and out_calls is 0. The caller commits nothing
    // unless out_calls == 1 (calibration Unsupported), and invalidates the rendered tiles afterwards (I-CANON-NOLIE).
    gp::CspSandbox::Status ensure_rendered_snapped(const gp::UiThreadToken& ui, const gp::SurfaceDesc& real, const int32_t rect[4],
                                                   uint8_t lod_k, double off_x, double off_y, uint32_t& out_calls) noexcept {
        out_calls = 0u;
        if (!real.is_lazy() || real.layer_ptr == 0u) return gp::CspSandbox::Status::Refused;
        pose3d::CanonSnapScope scope(real.layer_ptr, off_x, off_y);
        const gp::CspSandbox::Status st = sandbox_.ensure_rendered(ui, real.layer_ptr, real.layer_ctrl, rect, lod_k);
        const uint32_t calls = scope.calls(), hits = scope.cam_hits();
        canon_stats_.cam_hits += hits;
        canon_stats_.raw_calls += calls;
        out_calls = (calls == 1u && hits != 1u) ? 0u : calls;
        return st;
    }

    gp::CanonConfig canon_cfg() const noexcept {
        gp::CanonConfig cfg{};
        cfg.enabled     = canon_applied_;
        cfg.subpixel    = canon_subpixel_cfg_.load(std::memory_order_relaxed);
        cfg.snap        = canon_snap_cfg_.load(std::memory_order_relaxed) && sandbox_.can_invalidate() &&
                          pose3d::g_canon_cam_seam.load(std::memory_order_relaxed); // no camera seam: phase classes
        cfg.phase_div   = static_cast<uint8_t>(canon_phase_div_cfg_.load(std::memory_order_relaxed));
        cfg.audit_every = canon_audit_every_cfg_.load(std::memory_order_relaxed);
        cfg.audit_lsb   = canon_audit_lsb_cfg_.load(std::memory_order_relaxed);
        return cfg;
    }

    // Section 3.6: canonical strips of this paint (UI thread, quiet pool, I-CANON-UI).
    gp::CanonFrameResult run_canon_strips(const gp::UiThreadToken& ui, const gp::ViewWindow& win, uint32_t& out_us) noexcept {
        LARGE_INTEGER qf{}, q0{}, q1{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        gp::CanonFrameResult r = gp::CanonFrameResult::Stock;
        if (!engine_.is_ready()) return r;
        CanonBackendImpl be(*this, ui);
        const gp::CanonConfig cfg = canon_cfg();
        if (!cfg.snap) {
            for (const gp::CanonLayerRef& cr : scene_scratch_.canon) {
                if (canon_driver_.snap_state(cr.real_key) == gp::CanonSnapState::Unknown) canon_driver_.force_snap_unsupported(cr.real_key);
            }
        }
        try {
            r = canon_driver_.run(engine_, scene_scratch_, surf_scratch_, win, be, cfg, canon_stats_);
        } catch (...) {
            r = gp::CanonFrameResult::Stock;
        }
        if (gp::CspSandbox::tripped()) r = gp::CanonFrameResult::Faulted;
        QueryPerformanceCounter(&q1);
        const int64_t f = (qf.QuadPart > 0) ? qf.QuadPart : 10000000LL;
        out_us = static_cast<uint32_t>(std::min<int64_t>(((q1.QuadPart - q0.QuadPart) * 1000000LL) / f, 0x7FFFFFFFLL));
        stats.gp_canon_us_last.store(out_us, std::memory_order_relaxed);
        publish_canon_telemetry();
        return r;
    }

    // I-CANON-SETTLE: play stop, lease release, Stock paint, salt bump. Invalidates every level of each canonical layer
    // presented since the last settle, so CSP's own paint renders the frame fresh.
    void canon_settle() noexcept {
        if (canon_driver_.layers() == 0u || gp::CspSandbox::tripped()) return;
        if (gp::g_vram_process_detaching.load(std::memory_order_acquire)) return; // never call CSP under the loader lock
        const auto tok = gp::try_ui_token(ui_tid_);
        if (!tok) return;
        CanonBackendImpl be(*this, *tok);
        if (canon_driver_.settle_all(be, canon_stats_) != 0u) {
            stats.gp_canon_inval.store(canon_stats_.inval, std::memory_order_relaxed);
        }
    }

    void publish_canon_telemetry() noexcept {
        const CspSceneReader::PoseBuildStats& bs = scene_reader_.pose_build_stats();
        stats.gp_canon_layers_last.store(bs.canon, std::memory_order_relaxed);
        stats.gp_canon_spaces.store(engine_.canon_spaces_live(), std::memory_order_relaxed);
        stats.gp_canon_slots.store(engine_.canon_slots_live(), std::memory_order_relaxed);
        stats.gp_canon_frames_hit.store(canon_stats_.frames_hit, std::memory_order_relaxed);
        stats.gp_canon_frames_strip.store(canon_stats_.frames_strip, std::memory_order_relaxed);
        stats.gp_canon_frames_full.store(canon_stats_.frames_full, std::memory_order_relaxed);
        stats.gp_canon_frames_stock.store(canon_stats_.frames_stock, std::memory_order_relaxed);
        stats.gp_canon_tiles_er.store(canon_stats_.tiles_er, std::memory_order_relaxed);
        stats.gp_canon_commit_rects.store(canon_stats_.commit_rects, std::memory_order_relaxed);
        stats.gp_canon_snap_calls.store(canon_stats_.snap_calls, std::memory_order_relaxed);
        stats.gp_canon_inval.store(canon_stats_.inval, std::memory_order_relaxed);
        stats.gp_canon_disp_int.store(canon_stats_.disp_int, std::memory_order_relaxed);
        stats.gp_canon_disp_frac.store(canon_stats_.disp_frac, std::memory_order_relaxed);
        stats.gp_canon_audit_ok.store(canon_stats_.audit_ok, std::memory_order_relaxed);
        stats.gp_canon_audit_bad.store(canon_stats_.audit_bad, std::memory_order_relaxed);
        stats.gp_canon_sentinel_bad.store(canon_stats_.sentinel_bad, std::memory_order_relaxed);
        stats.gp_canon_commit_fail.store(engine_.canon_commit_fail(), std::memory_order_relaxed);
        stats.gp_canon_refresh_fail.store(canon_stats_.refresh_fail, std::memory_order_relaxed);
        stats.gp_canon_cam_hits.store(canon_stats_.cam_hits, std::memory_order_relaxed);
        stats.gp_canon_probes.store(canon_stats_.probes, std::memory_order_relaxed);
        stats.gp_canon_probe_waits.store(canon_stats_.probe_waits, std::memory_order_relaxed);
        stats.gp_canon_raw_calls.store(canon_stats_.raw_calls, std::memory_order_relaxed);
        stats.gp_canon_audit_inconclusive.store(canon_stats_.audit_inconclusive, std::memory_order_relaxed);
        stats.gp_canon_audit_isolated.store(canon_stats_.audit_isolated, std::memory_order_relaxed);
        stats.gp_canon_last_reject.store(bs.canon_rej_mask, std::memory_order_relaxed);
        stats.gp_canon_latched.store(canon_driver_.latched_count(), std::memory_order_relaxed);
        if (!scene_scratch_.canon.empty()) {
            const gp::CanonLayerRef& cr = scene_scratch_.canon.back();
            stats.gp_canon_snap_state.store(static_cast<uint32_t>(canon_driver_.snap_state(cr.real_key)), std::memory_order_relaxed);
        }
        stats.gp_canon_t_x_milli.store(static_cast<int64_t>(std::llround(bs.canon_tx * 1000.0)), std::memory_order_relaxed);
        stats.gp_canon_t_y_milli.store(static_cast<int64_t>(std::llround(bs.canon_ty * 1000.0)), std::memory_order_relaxed);
        stats.gp_canon_d_x.store(bs.canon_dx, std::memory_order_relaxed);
        stats.gp_canon_d_y.store(bs.canon_dy, std::memory_order_relaxed);
        stats.gp_canon_r_x_milli.store(static_cast<int32_t>(std::lround(bs.canon_rx * 1000.0)), std::memory_order_relaxed);
        stats.gp_canon_r_y_milli.store(static_cast<int32_t>(std::lround(bs.canon_ry * 1000.0)), std::memory_order_relaxed);
        stats.gp_canon_cache_ox.store(bs.canon_cox, std::memory_order_relaxed);
        stats.gp_canon_cache_oy.store(bs.canon_coy, std::memory_order_relaxed);
    }

    // PR 4: one bounded materialize-ahead kick (gp_mat_ahead.hpp: I-AHEAD-STATIC / I-AHEAD-BUDGET /
    // I-AHEAD-SANDBOX). Never touches the active frame's layers: candidates are static CspLazy leaves of
    // inactive cels only, warmed through CspSandbox::ensure_rendered (ScopedCspMaterializeOp + SEH latch).
    void maybe_materialize_ahead(const gp::FrameScene& sc, const gp::ViewWindow& win) noexcept {
        stats.gp_ahead_cands_last.store(static_cast<uint32_t>(sc.ahead.size()), std::memory_order_relaxed);
        stats.gp_homog_layers_last.store(static_cast<uint32_t>(sc.homographies.size()), std::memory_order_relaxed);
        if (sc.ahead.empty() || win.empty()) return;
        const auto tok = gp::try_ui_token(ui_tid_);
        gp::AheadGate g{};
        g.policy_enabled  = scene_reader_.policy().materialize_ahead_enabled();
        g.playing         = (session_.phase == gp::SessionPhase::Playing);
        g.sandbox_tripped = gp::CspSandbox::tripped();
        g.has_token       = tok.has_value();
        g.census          = sc.census;
        g.cur_deferred    = last_frame_mat_deferred_;
        g.cur_mat_us      = last_frame_mat_us_;
        ahead_cands_.clear();
        try {
            for (const gp::LazyLayerRef& lz : sc.ahead) {
                gp::AheadCandidate c{};
                c.layer_ptr       = lz.layer_ptr;
                c.layer_ctrl      = lz.layer_ctrl;
                c.cache_key       = lz.cache_ptr;
                c.feature         = lz.feature;
                c.frame_dependent = (lz.flags & gp::kLazyAlwaysEnsure) != 0u;
                ahead_cands_.push_back(c);
            }
        } catch (...) {
            ahead_cands_.clear();
            return;
        }
        auto ensure = [&](const gp::AheadCandidate& c, const int32_t* rect, int32_t lod) noexcept {
            return sandbox_.ensure_rendered(*tok, c.layer_ptr, c.layer_ctrl, rect, lod); // only reached with a token
        };
        auto now_us = []() noexcept -> uint64_t {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        };
        const gp::AheadResult r = gp::run_materialize_ahead(std::span<const gp::AheadCandidate>(ahead_cands_), win,
                                                            sc.canvas_w, sc.canvas_h, g, ahead_state_, ensure, now_us);
        stats.gp_ahead_skip_last.store(static_cast<uint32_t>(r.skip), std::memory_order_relaxed);
        if (r.skip == gp::AheadSkip::Disabled || r.skip == gp::AheadSkip::NotPlaying) return;
        stats.gp_ahead_kicks_total.fetch_add(1, std::memory_order_relaxed);
        if (r.skip == gp::AheadSkip::Faulted) { on_sandbox_tripped(); return; } // I-SEH-LATCH
        if (!r.ran) return;
        stats.gp_ahead_calls_total.fetch_add(r.calls, std::memory_order_relaxed);
        stats.gp_ahead_us_last.store(r.elapsed_us, std::memory_order_relaxed);
        if (r.elapsed_us > gp::kAheadCapUs) stats.gp_ahead_backoffs_total.fetch_add(1, std::memory_order_relaxed);
        // I-MAT-INVAL: the warmed cache is not part of this scene; drop any stale surface_cache_ entry so the
        // cel's next appearance re-registers fresh TileEntry tables (tile-write hooks stay armed: I-MAT-CTX).
        scene_reader_.evict_surface_cache_key(static_cast<uint64_t>(r.cache_key));
    }

    static void dwm_flush_safe() noexcept {
        using DwmFlushFn = HRESULT(WINAPI*)();
        static std::atomic<DwmFlushFn> s_fn{ nullptr };
        static std::atomic<bool>       s_inited{ false };
        if (!s_inited.load(std::memory_order_acquire)) {
            HMODULE hm = GetModuleHandleW(L"dwmapi.dll");
            if (!hm) hm = LoadLibraryW(L"dwmapi.dll");
            DwmFlushFn fn = hm ? reinterpret_cast<DwmFlushFn>(GetProcAddress(hm, "DwmFlush")) : nullptr;
            s_fn.store(fn, std::memory_order_release);
            s_inited.store(true, std::memory_order_release);
        }
        if (DwmFlushFn fn = s_fn.load(std::memory_order_acquire)) {
            fn();
        }
    }

    void fallback_to_stock(
        uint64_t            doc_id,
        D3D11FlipPresenter& presenter,
        bool                latch_for_doc = true,
        bool                can_settle_this_paint = false,
        const void*         settle_off = nullptr,
        bool*               out_expect_settle = nullptr
    ) noexcept {
        wait_and_cancel_preplan();
        invalidate_same_frame_reuse();
        canon_settle(); // I-CANON-SETTLE: a Stock paint renders every canonical layer fresh
        if (latch_for_doc) latch_fallback(doc_id);
        interactive_mode_.store(0u, std::memory_order_relaxed);

        if (presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease) {
            const bool already_settling =
                (session_.phase == gp::SessionPhase::SettlePaint ||
                 session_.phase == gp::SessionPhase::SettleBlit);
            if (!already_settling) {
                const D3D11FlipRect sc_q = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
                if (!sc_q.empty()) presenter.queue_mirror_sample_16(sc_q); // what the settle is compared against
                // Issue #111 P0/P1: keep the overlay UP until CSP paints a fresh covering CPU frame
                // (and EndPaint + GdiFlush + DwmFlush complete), instead of detaching early over stale pixels!
                stats.frames_fallback.fetch_add(1, std::memory_order_relaxed);
                gp::SessionEffects eff{};
                session_ = gp::reduce_session(session_, gp::SessionEvent::FrameFailed, eff);
                stop_stamp_ms_           = GetTickCount64();
                force_settle_reinv_sent_ = false;
            }
            pending_settle_from_fallback_ = true;
            if (session_.phase == gp::SessionPhase::SettlePaint ||
                session_.phase == gp::SessionPhase::SettleBlit) {
                if (can_settle_this_paint && out_expect_settle) {
                    if (session_.phase == gp::SessionPhase::SettlePaint) {
                        gp::SessionEffects seff{};
                        session_ = gp::reduce_session(session_, gp::SessionEvent::SettlePaintDone, seff);
                    }
                    expected_settle_off_ = settle_off;
                    *out_expect_settle   = true;
                } else if (!pending_settle_detach_.load(std::memory_order_acquire)) {
                    HWND h = presenter.active_hwnd();
                    const D3D11FlipRect sc = !presenter.scope_rect().empty() ? presenter.scope_rect() : last_scope_rc_;
                    const uint64_t now_fb = GetTickCount64();
                    if (!already_settling || (now_fb - last_settle_reinv_ms_) >= 50ULL) {
                        last_settle_reinv_ms_ = now_fb;
                        if (h && IsWindow(h)) {
                            invalidate_canvas_window(h, sc);
                        }
                    }
                }
            } else {
                // Not in SettlePaint (e.g., Armed): safe to detach cleanly with repaint.
                pending_settle_from_fallback_ = false;
                presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
                stats.settle_detaches_fallback.fetch_add(1, std::memory_order_relaxed);
            }
            stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
            return;
        }

        // No overlay mounted -> transition directly to Idle so lease_held never wedges!
        stats.frames_fallback.fetch_add(1, std::memory_order_relaxed);
        gp::SessionEffects eff{};
        session_ = gp::reduce_session(session_, gp::SessionEvent::DisableOrStockMode, eff);
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
    }

    void fallback_to_stock(
        uint64_t            doc_id,
        D3D11FlipPresenter& presenter,
        bool                latch_for_doc,
        bool                can_settle_this_paint,
        const void*         settle_off,
        bool&               out_expect_settle
    ) noexcept {
        fallback_to_stock(doc_id, presenter, latch_for_doc, can_settle_this_paint, settle_off, &out_expect_settle);
    }

    // Is this document's paint left to the CPU? Playback stays there until it stops. A pan or scrub may try again after
    // a pause: most reasons for the latch (a driver reset, memory taken by another program, a layer in mid-edit) pass by
    // themselves.
    bool fallback_latched(uint64_t doc_id, bool is_playback, uint64_t now_ms) noexcept {
        if (session_fallback_doc_ == 0ULL || session_fallback_doc_ != doc_id) return false;
        if (is_playback || fallback_latch_ms_ == 0ULL || now_ms < fallback_latch_ms_ || (now_ms - fallback_latch_ms_) < fallback_retry_ms_) return true;
        session_fallback_doc_ = 0ULL;
        // Where a failed try is a visible hitch the pause doubles until a frame reaches the screen. A scene the GPU path
        // refuses is refused in well under a millisecond, so it stays at the short pause.
        if (fallback_hitched_) fallback_retry_ms_ = std::min<uint64_t>(fallback_retry_ms_ * 2ULL, kFallbackRetryMaxMs);
        return false;
    }

    // "In a row" means in the same document.
    void note_streak_doc(uint64_t doc_id) noexcept {
        if (doc_id == streak_doc_) return;
        streak_doc_          = doc_id;
        present_fail_streak_ = 0u;
        incomplete_streak_   = 0u;
    }

    void latch_fallback(uint64_t doc_id, bool hitched = false) noexcept {
        if (doc_id != fallback_retry_doc_) {
            fallback_retry_doc_ = doc_id;
            fallback_retry_ms_  = kFallbackRetryMs;
        }
        session_fallback_doc_ = doc_id;
        fallback_hitched_     = hitched;
        fallback_latch_ms_    = GetTickCount64();
    }

    // One-time proof that this PC's graphics card and driver compute the same pixels as the CPU reference (gp_selftest.hpp).
    // Repeated only after a device loss: a driver update in mid-session is a different driver.
    bool run_gpu_selftest(D3D11FlipPresenter& presenter) noexcept {
        const uint64_t losses = presenter.device_losts_count();
        const uint32_t retry  = GpuHealth::get().retry_gen();
        const bool same_card = (selftest_losses_ == losses && selftest_retry_gen_ == retry);
        if (!same_card) selftest_tries_ = 0u;
        if (selftest_state_ != 0u && same_card) {
            // "Could not run" (short of memory at that moment) gets a few more tries, well apart.
            const bool again = selftest_state_ == 3u && selftest_tries_ < kSelfTestTries && GetTickCount64() >= selftest_again_ms_;
            if (!again) return selftest_state_ != 2u;
        }
        const auto dref = presenter.device_ref();
        if (!dref.dev || !dref.ctx) return false;
        const gp::SelfTestResult r = gp::run_gpu_selftest(dref.dev, dref.ctx);
        invalidate_same_frame_reuse(); // the probe shared our immediate context
        stats.gp_selftest_us.store(r.elapsed_us, std::memory_order_relaxed);
        stats.gp_selftest_bad.store(r.bad, std::memory_order_relaxed);
        stats.gp_selftest_max.store(r.max_diff, std::memory_order_relaxed);
        // Unavailable (no memory for the probe) says nothing about the pixels: recorded, never held against the card.
        selftest_state_     = (r.verdict == gp::SelfTestVerdict::Pass) ? 1u : ((r.verdict == gp::SelfTestVerdict::WrongPixels) ? 2u : 3u);
        selftest_losses_    = losses;
        selftest_retry_gen_ = retry;
        selftest_again_ms_  = GetTickCount64() + kSelfTestAgainMs;
        ++selftest_tries_;
        stats.gp_selftest_state.store(selftest_state_, std::memory_order_relaxed);
        if (selftest_state_ != 2u) return true;
        stats.init_fail_step.store(5u, std::memory_order_relaxed);
        GpuHealth::get().note(GpuFault::WrongPixels, GetTickCount64());
        return false;
    }

    void note_lowering_telemetry(const gp::FrameScene& sc) noexcept {
        stats.gp_rung_mask.store(sc.rung_mask, std::memory_order_relaxed);
        if (sc.mask_dups != 0u) stats.gp_mask_dup_total.fetch_add(sc.mask_dups, std::memory_order_relaxed);
        stats.gp_proxy_fx_layers_last.store(static_cast<uint32_t>(sc.proxy_fx.size()), std::memory_order_relaxed);
        if (const gp::FxProxyReject r = scene_reader_.last_fx_reject(); r != gp::FxProxyReject::None) {
            stats.gp_proxy_fx_reject_last.store(static_cast<uint32_t>(r), std::memory_order_relaxed); // PR 3B
        }
    }

    void invalidate_same_frame_reuse() noexcept {
        last_rendered_srv_          = nullptr;
        last_rendered_exact_        = false;
        last_rendered_pan_reusable_ = false;
        last_rendered_final_        = false;
        last_rendered_content_gen_  = 0ULL;
    }

    static void release_model_sp(void* model, void* model_ctrl) noexcept {
        if (model_ctrl) {
            if (auto fn_dtor = g_sym_table.helper_fn<CspSceneReader::Void1Fn>("SharedPtr::Dtor")) {
                BoostSharedPtr tmp{ static_cast<uint8_t*>(model), static_cast<uint8_t*>(model_ctrl) };
                fn_dtor(&tmp);
            }
        }
    }

    // Phase 2C: Dedicated Background Async Pre-Planner
    struct PreplanSharedState {
        std::mutex              mtx;
        std::condition_variable cv;
        std::condition_variable done_cv;
        std::atomic<bool>       alive{true};
        bool                    stop    = false;
        bool                    has_job = false;
        bool                    busy    = false;
    };

    void ensure_preplan_worker() noexcept {
        if (preplan_thread_.joinable()) return;
        try {
            if (!preplan_state_) {
                preplan_state_ = std::make_shared<PreplanSharedState>();
            }
            preplan_state_->alive.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(preplan_state_->mtx);
                preplan_state_->stop    = false;
                preplan_state_->has_job = false;
                preplan_state_->busy    = false;
            }
            std::shared_ptr<PreplanSharedState> st = preplan_state_;
            preplan_thread_ = std::thread([this, st]() { preplan_worker_loop(st); });
        } catch (...) {
        }
    }

    void wait_preplan_done() noexcept {
        if (preplan_state_) {
            std::unique_lock<std::mutex> lk(preplan_state_->mtx);
            preplan_state_->done_cv.wait(lk, [&]() {
                return (!preplan_state_->busy && !preplan_state_->has_job) ||
                       !preplan_state_->alive.load(std::memory_order_acquire);
            });
        }
        if (pre_model_ctrl_) {
            release_model_sp(pre_model_, pre_model_ctrl_);
            pre_model_      = nullptr;
            pre_model_ctrl_ = nullptr;
        }
    }

    void wait_and_cancel_preplan() noexcept {
        wait_preplan_done();
        if (pre_job_.prepared) {
            engine_.cancel_preplan(pre_job_);
        }
        pre_doc_id_      = 0ULL;
        pre_content_gen_ = 0ULL;
        pre_tile_seq_    = 0ULL;
        pre_colorize_h_  = ~0ULL;
    }

    void stop_preplan_worker() noexcept {
        if (preplan_state_) {
            wait_and_cancel_preplan();
            preplan_state_->alive.store(false, std::memory_order_release);
            if (preplan_thread_.joinable()) {
                {
                    std::lock_guard<std::mutex> lk(preplan_state_->mtx);
                    preplan_state_->stop = true;
                }
                preplan_state_->cv.notify_all();
                HANDLE h = reinterpret_cast<HANDLE>(preplan_thread_.native_handle());
                if (h && WaitForSingleObject(h, 500u) == WAIT_OBJECT_0) {
                    preplan_thread_.join();
                } else {
                    preplan_thread_.detach();
                }
                std::lock_guard<std::mutex> lk(preplan_state_->mtx);
                preplan_state_->stop = false;
            }
        }
    }

    void preplan_worker_loop(std::shared_ptr<PreplanSharedState> st) noexcept {
        install_thread_stack_guarantee(32768u);
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(st->mtx);
                st->cv.wait(lk, [&]() {
                    return st->stop || st->has_job || !st->alive.load(std::memory_order_acquire);
                });
                if (!st->alive.load(std::memory_order_acquire) || (st->stop && !st->has_job)) {
                    st->busy = false;
                    lk.unlock();
                    st->done_cv.notify_all();
                    break;
                }
                st->has_job = false;
            }
            if (st->alive.load(std::memory_order_acquire)) {
                uint32_t fault_code = 0u;
                const bool ok = seh_try_call([&]() {
                    auto mt_leaf = [this](size_t count, auto&& fn) {
                        if (count <= 1u || pre_threads_ <= 1u || !pre_dispatch_fn_ || !pre_pool_ctx_) {
                            for (size_t i = 0u; i < count; ++i) fn(i);
                            return;
                        }
                        struct DispatchBox { decltype(&fn) fn_ptr; } box{ &fn };
                        pre_dispatch_fn_(
                            pre_pool_ctx_, static_cast<int32_t>(count),
                            [](void* p, int32_t idx) { (*reinterpret_cast<DispatchBox*>(p)->fn_ptr)(static_cast<size_t>(idx)); },
                            &box, pre_threads_
                        );
                    };
                    engine_.run_async_preplan_cpu(pre_job_, pre_scene_, pre_surfaces_, tile_src_, mt_leaf);
                }, &fault_code);
                if (!ok) {
                    CrashShieldRegistry::get().record_fault(
                        ShieldEngine::GpuPlayback, fault_code, 0u, "preplan_worker_loop");
                }
            }
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->busy = false;
            }
            st->done_cv.notify_all();
        }
    }

    void save_parity_bmp_and_hash(const std::vector<uint32_t>& bgra, int32_t w, int32_t h) noexcept {
        uint64_t fnv = 14695981039346656037ULL;
        for (uint32_t px : bgra) {
            fnv ^= (px & 0xFFu);        fnv *= 1099511628211ULL;
            fnv ^= ((px >> 8) & 0xFFu); fnv *= 1099511628211ULL;
            fnv ^= ((px >> 16) & 0xFFu);fnv *= 1099511628211ULL;
            fnv ^= ((px >> 24) & 0xFFu);fnv *= 1099511628211ULL;
        }
        parity_w_   = w;
        parity_h_   = h;
        parity_fnv_ = fnv;
        if (parity_bmp_path_[0] && w > 0 && h > 0) {
            FILE* f = nullptr;
            if (fopen_s(&f, parity_bmp_path_, "wb") == 0 && f) {
                const uint32_t row_bytes = static_cast<uint32_t>(w) * 4u;
                const uint32_t img_bytes = row_bytes * static_cast<uint32_t>(h);
                uint8_t hdr[54]{};
                hdr[0] = 'B'; hdr[1] = 'M';
                const uint32_t fsz = 54u + img_bytes;
                std::memcpy(hdr + 2,  &fsz, 4);
                const uint32_t off = 54u;
                std::memcpy(hdr + 10, &off, 4);
                const uint32_t bisz = 40u;
                std::memcpy(hdr + 14, &bisz, 4);
                std::memcpy(hdr + 18, &w, 4);
                const int32_t neg_h = -h;
                std::memcpy(hdr + 22, &neg_h, 4);
                const uint16_t planes = 1u, bpp = 32u;
                std::memcpy(hdr + 26, &planes, 2);
                std::memcpy(hdr + 28, &bpp, 2);
                std::memcpy(hdr + 34, &img_bytes, 4);
                std::fwrite(hdr, 1, 54, f);
                std::fwrite(bgra.data(), 4, bgra.size(), f);
                std::fclose(f);
            }
        }
        parity_dump_ready_.store(true, std::memory_order_release);
    }

    GpuTileEpochTable*    epoch_tbl_          = nullptr;
    CspSceneReader        scene_reader_{};
    CspTileDataSource     tile_src_{};
    gp::GpuPlaybackEngine engine_{};
    gp::SessionState      session_{};
    gp::FrameScene        scene_scratch_{};
    gp::SurfaceTable      surf_scratch_{};

    std::atomic<bool>     enabled_{false};
    int32_t               vram_mb_cfg_        = 0;
    uint32_t              first_frame_ms_cfg_ = 80u;
    uint32_t              lut_vram_mb_cfg_    = gp::kDefaultLutMb;
    uint32_t              memo_share_pct_cfg_ = gp::PagePool::kDefaultMemoSharePct;
    uint32_t              mat_budget_ms_cfg_  = 2u;
    uint32_t              feature_mask_cfg_   = 0xFFFFFFFFu;
    // PR 1C CspSandbox state (UI thread; holds no CSP objects -> nothing to tear down in DllMain).
    gp::CspSandbox        sandbox_{};
    gp::AheadState        ahead_state_{};                 // PR 4 materialize-ahead (UI thread only)
    std::vector<gp::AheadCandidate> ahead_cands_;
    uint32_t              last_frame_mat_deferred_ = 0u;  // PR 4: this paint's lazy materialize outcome
    DeferredConvergenceState converge_{};                 // held-still deferred-tile follow-up invalidates
    uint32_t              last_frame_mat_us_       = 0u;
    gp::MatCtxHooks       mat_hooks_{};
    gp::CspSandbox::LogFn sandbox_log_        = nullptr;
    uint32_t              ui_tid_             = 0u;
    static constexpr uint32_t kMaxCompositeRenderers = 32u;
    std::atomic<void*>    composite_renderers_[kMaxCompositeRenderers]{};
    std::atomic<uint32_t> composite_renderer_next_{0u};
    uint64_t              last_logged_rej_key_ = 0ULL;
    uint32_t              rej_log_count_       = 0u;
    std::vector<gp::MaterializeReq> mat_reqs_;
    std::vector<gp::ProxyFxReq>     proxy_reqs_;     // PR 3B (UI thread only)
    gp::ProxyFxStaging              proxy_staging_;  // PR 3B bounded transient staging (<= 64 tiles)
    uint64_t                        proxy_log_ms_    = 0ULL;
    uint32_t                        proxy_log_count_ = 0u;
    std::unordered_set<uint64_t>    proxy_halo_ok_;  // PR 3B: fx keys whose cb52 halo <= formula (per session)
    std::unordered_set<uint64_t>    proxy_halo_bad_;
    std::atomic<uint64_t> csp_mem_limit_bytes_{0ULL};
    std::atomic<uint64_t> csp_priv_usage_bytes_{0ULL};
    uint64_t              dxgi_poll_ms_ = 0ULL;
    vram_exempt::BudgetPressure budget_pressure_{};
    std::atomic<bool>     vram_release_pending_{false};

    std::atomic<void*>    last_main_renderer_{nullptr};
    std::atomic<void*>    last_main_model_{nullptr};
    std::atomic<uint64_t> play_start_qpc_{0ULL};
    std::atomic<uint64_t> last_active_ms_{0ULL};
    bool                  first_frame_recorded_ = false;
    uint64_t              stop_stamp_ms_        = 0ULL;
    uint64_t              session_fallback_doc_ = 0ULL;
    static constexpr uint64_t kFallbackRetryMs    = 3000ULL;
    static constexpr uint64_t kFallbackRetryMaxMs = 60000ULL;
    static constexpr uint32_t kIncompleteGiveUp   = 3u;
    uint64_t              fallback_retry_ms_    = kFallbackRetryMs;
    uint64_t              fallback_retry_doc_   = 0ULL;   // the document fallback_retry_ms_ grew for
    bool                  fallback_hitched_     = false;
    uint32_t              present_fail_streak_  = 0u;     // frames in a row that never reached the screen
    uint64_t              streak_doc_           = 0ULL;
    uint64_t              fallback_latch_ms_    = 0ULL; // when session_fallback_doc_ was set
    uint64_t              play_refused_doc_     = 0ULL; // document whose current playback the play-start check refused
    static constexpr uint32_t kSelfTestTries   = 4u;
    static constexpr uint64_t kSelfTestAgainMs = 30000ULL;
    uint32_t              selftest_tries_       = 0u;
    uint64_t              selftest_again_ms_    = 0ULL;
    static constexpr uint32_t kFinishPasses    = 2u;    // extra tries to complete a frame in the same paint
    static constexpr uint32_t kFinishBudgetMs  = 250u;  // all tries together: uploads and CSP's own layer rendering
    bool                  complete_frames_cfg_    = true;
    uint32_t              mat_budget_override_ms_ = 0u;
    uint32_t              incomplete_streak_      = 0u;
    uint32_t              selftest_state_         = 0u; // 0 = not run, 1 = passed, 2 = failed, 3 = could not run
    uint64_t              selftest_losses_        = 0ULL;
    uint32_t              selftest_retry_gen_     = 0u;
    uint64_t              light_brush_doc_id_   = 0ULL;
    uint64_t              light_brush_scene_gen_= 0ULL;
    std::atomic<uint32_t> interactive_mode_{0u};
    std::atomic<uint64_t> interactive_last_ms_{0ULL};
    D3D11FlipRect         last_scope_rc_{};
    std::atomic<bool>     pending_settle_detach_{false};
    SettleLatchGate       settle_latch_{};
    UINT_PTR              settle_latch_timer_id_        = 0u;
    TIMERPROC             settle_latch_timer_proc_      = nullptr;
    bool                  pending_settle_repaint_       = false;
    bool                  pending_settle_from_fallback_ = false;
    bool                  pending_settle_from_ceiling_  = false;
    uint64_t              session_start_mip_l0s_        = 0ULL;
    uint16_t              last_settle_ms_               = 0u;
    uint16_t              last_latch_df_                = 0u;
    uint16_t              last_latch_ms_                = 0u;
    uint8_t               last_latch_non_pri_           = 0u;
    bool                  in_timeout_redraw_            = false;
    bool                  timeout_redraw_saw_paint_     = false;
    bool                  timeout_redraw_saw_blit_      = false;
    bool                  stale_reject_latched_         = false;
    uint8_t               timeout_retries_              = 0u;
    D3D11FlipRect         settle_target_scope_{};
    D3D11FlipRect         pending_post_detach_inv_{};
    const void*           expected_settle_off_          = nullptr;

    void ensure_settle_latch_timer() noexcept {
        if (settle_latch_timer_id_ == 0u && settle_latch_timer_proc_ != nullptr) {
            settle_latch_timer_id_ = ::SetTimer(nullptr, 0u, 16u, settle_latch_timer_proc_);
        }
    }
    void kill_settle_latch_timer() noexcept {
        if (settle_latch_timer_id_ != 0u) {
            ::KillTimer(nullptr, settle_latch_timer_id_);
            settle_latch_timer_id_ = 0u;
        }
    }
    void clear_pending_settle_latch(bool count_cancel = false) noexcept {
        kill_settle_latch_timer();
        if (count_cancel && settle_latch_.armed) {
            stats.settle_latch_cancelled.fetch_add(1, std::memory_order_relaxed);
        }
        settle_latch_.reset();
        pending_settle_from_ceiling_ = false;
        stale_reject_latched_        = false;
        settle_target_scope_         = D3D11FlipRect{};
        pending_post_detach_inv_     = D3D11FlipRect{};
        timeout_retries_             = 0u;
        pending_settle_detach_.store(false, std::memory_order_release);
    }

    std::atomic<bool>     want_parity_dump_{false};
    std::atomic<bool>     parity_dump_ready_{false};
    char                  parity_bmp_path_[512]{};
    int32_t               parity_w_   = 0;
    int32_t               parity_h_   = 0;
    uint64_t              parity_fnv_ = 0ULL;

    // Phase 2A: Same-Frame Zero-Work Reuse snapshot
    uint64_t                  last_rendered_doc_id_      = 0ULL;
    uint64_t                  last_rendered_content_gen_ = 0ULL;
    // PR 1D (I-KEY-COMPLETE): scene_colorize_hash of the last rendered scene and of the newest scene built
    // (render path or async pre-plan); a difference forces rmiss bit 10 and fails preplan_match.
    uint64_t                  last_rendered_colorize_h_  = 0ULL;
    uint64_t                  latest_colorize_h_         = 0ULL;
    // PR 2A (I-KEY-COMPLETE / I-LUT-EXACT-INVAL): scene_adjust_hash of the last rendered / newest scene, the
    // AdjustLut layers of the last rendered scene (reuse recheck) and the per-layer certified tables.
    uint64_t                  last_rendered_adjust_h_    = 0ULL;
    uint64_t                  latest_adjust_h_           = 0ULL;
    gp::FrameScene            last_adjust_scene_{};
    std::unordered_map<uint64_t, gp::AdjustCacheEntry> adjust_cache_;
    uint64_t                  lut_frame_no_              = 1ULL;
    // PR 2B: chunked Color Profile Proofing LUT bake (UI thread; keyed by the PWRender proof content hash).
    gp::ProofBaker            proof_baker_{};
    uint64_t                  last_rendered_tile_seq_    = 0ULL;
    uint64_t                  last_rendered_dev_gen_     = 0ULL;
    int32_t                   last_rendered_cw_          = 0;
    int32_t                   last_rendered_ch_          = 0;
    int32_t                   last_rendered_hide_draft_  = 0;
    gp::ViewWindow            last_rendered_win_{};
    ID3D11ShaderResourceView* last_rendered_srv_         = nullptr;
    int32_t                   last_rendered_w_           = 0;
    int32_t                   last_rendered_h_           = 0;
    int32_t                   last_rendered_org_x_       = 0; // FrameWindow origin of last_rendered_srv_
    int32_t                   last_rendered_org_y_       = 0;
    bool                      last_rendered_exact_        = false;
    bool                      last_rendered_pan_reusable_ = false;
    uint64_t                  render_seq_counter_         = 0ULL;  // GpuViewportFrameParams::render_seq source
    uint64_t                  last_rendered_seq_          = 0ULL;
    bool                      scrub_refine_pending_       = false; // last Scrub frame was a preview (LOD > view / deferred)
    uint32_t                  scrub_refine_attempts_      = 0u;
    uint64_t                  last_scrub_refine_ms_       = 0ULL;
    void invalidate_canvas_window(HWND h, const D3D11FlipRect& sc) const noexcept {
        if (!h || !IsWindow(h)) return;
        RECT r{};
        const RECT* rp = nullptr;
        if (!sc.empty()) {
            r = RECT{ sc.x0, sc.y0, sc.x1, sc.y1 };
            rp = &r;
        }
        if (window_invalidate_fn_) {
            window_invalidate_fn_(h, rp);
        } else {
            ::InvalidateRect(h, rp, FALSE);
        }
    }

    uint64_t                  last_settle_reinv_ms_      = 0ULL;
    bool                      force_settle_reinv_sent_   = false;
    WindowInvalidateFn        window_invalidate_fn_      = nullptr;
    double                    last_presented_m6_[6]{};
    int32_t                   last_presented_org_x_      = 0;
    int32_t                   last_presented_org_y_      = 0;
    double                    last_presented_bias_x_     = 0.0;
    double                    last_presented_bias_y_     = 0.0;
    bool                      has_last_presented_m6_     = false;
    // P1-15 per-document composite LOD cap (deepest native CSP mip over color surfaces).
    uint64_t                  doc_max_mip_doc_           = 0ULL;
    uint8_t                   doc_max_mip_               = gp::kMaxLod;
    uint64_t                  doc_has_heavy_lazy_doc_    = 0ULL;
    bool                      doc_has_heavy_lazy_        = false;

    using LeafDispatchFn = void (*)(void*, int32_t, void (*)(void*, int32_t), void*, uint32_t) noexcept;
    std::shared_ptr<PreplanSharedState> preplan_state_{ std::make_shared<PreplanSharedState>() };
    std::thread                         preplan_thread_;
    gp::GpuPlaybackEngine::PreplannedFrame pre_job_{};
    gp::FrameScene                     pre_scene_{};
    gp::SurfaceTable                   pre_surfaces_{};
    void*                              pre_model_       = nullptr;
    void*                              pre_model_ctrl_  = nullptr;
    uint64_t                           pre_doc_id_      = 0ULL;
    uint64_t                           pre_content_gen_ = 0ULL;
    uint64_t                           pre_colorize_h_  = ~0ULL;
    uint64_t                           pre_adjust_h_    = ~0ULL;
    uint64_t                           pre_tile_seq_    = 0ULL;
    uint32_t                           pre_layers_tot_  = 0u;
    uint32_t                           pre_layers_vis_  = 0u;
    void*                              pre_pool_ctx_    = nullptr;
    LeafDispatchFn                     pre_dispatch_fn_ = nullptr;
    uint32_t                           pre_threads_     = 1u;

    static constexpr uint32_t          kMaxTeRanges = 1024u;
    TeRange                            doc_te_ranges_[kMaxTeRanges]{};
    uint32_t                           doc_te_count_      = 0u;
    std::atomic<uint32_t>              doc_te_seq_{0u};
    std::atomic<bool>                  doc_te_active_{false};
    uint64_t                           doc_te_doc_id_     = 0ULL;
    uint64_t                           doc_te_sig_        = 0ULL;

    // E82 pose-keyed 3D cache (UI thread only, except the *_cfg_ atomics).
    std::atomic<bool>                  pose_enabled_cfg_{true};
    std::atomic<uint32_t>              pose_vram_pct_cfg_{50u};
    std::atomic<uint32_t>              pose_max_poses_cfg_{2048u};
    std::atomic<uint32_t>              pose_audit_every_cfg_{0u};
    bool                               pose_enabled_applied_   = false;
    bool                               pose_arm_pending_       = false;
    bool                               pose_audit_armed_       = false;
    bool                               pose_audit_periodic_    = false;
    bool                               pose_audit_logged_      = false;
    bool                               pose_salt_bump_pending_ = false;
    uint32_t                           pose_audit_arm_age_     = 0u;
    uint32_t                           pose_audit_cursor_      = 0u;
    uint32_t                           pose_hits_since_audit_  = 0u;
    uint64_t                           pose_audit_cur_         = 0ULL;
    uint64_t                           pose_salt_              = 1ULL;
    uint64_t                           pose_evict_seen_        = 0ULL;
    uint64_t                           pre_pose_sig_           = 0ULL;
    gp::ViewWindow                     pose_adm_win_{};
    gp::PoseAdmission                  pose_admission_{};
    std::unordered_map<uint64_t, uint64_t> pose_last_good_;   // stable_key -> page_key of the last fully shown pose
    std::unordered_set<uint64_t>       pose_audited_;
    std::vector<std::pair<uint64_t, uint64_t>> pose_before_;  // (stable_key, pose_key) before EnsureRendered
    std::vector<uint32_t>              pose_px_;              // one 256x256 staging tile
    // E82 pose hygiene + duplicate paints + canonical 3D (canonical design Sections 3 - 5; UI thread only, except the
    // *_cfg_ atomics).
    std::atomic<bool>                  canon_enabled_cfg_{true};
    std::atomic<bool>                  canon_subpixel_cfg_{true};
    std::atomic<bool>                  canon_snap_cfg_{true};
    std::atomic<uint32_t>              canon_phase_div_cfg_{4u};
    std::atomic<uint32_t>              canon_audit_every_cfg_{1u};
    std::atomic<uint32_t>              canon_audit_lsb_cfg_{2u};
    std::atomic<uint32_t>              idle_pressure_ms_cfg_{20000u};
    bool                               canon_applied_      = false;
    PoseConfigState                    pose_cfg_state_{};
    PoseAdmitMemo                      pose_admit_memo_{};
    gp::ViewWindow                     pose_ctx_win_{};
    bool                               pose_ctx_quiet_     = false;
    bool                               last_rendered_final_ = false;
    gp::CanonDriver                    canon_driver_{};
    std::vector<gp::TileXY>            pose_batch_tiles_;
    gp::CanonStats                     canon_stats_{};
public:
    // Test seams (headless): canonical driver state, last canonical stats, and fallback-settle verification.
    gp::CanonDriver&       debug_canon_driver() noexcept { return canon_driver_; }
    const gp::CanonStats&  debug_canon_stats() const noexcept { return canon_stats_; }
    bool                   debug_last_rendered_final() const noexcept { return last_rendered_final_; }
    void debug_seed_playing_session_for_test(uint64_t doc_id, const D3D11FlipRect& scope, uint32_t mode = 2u) noexcept {
        enabled_.store(true, std::memory_order_release);
        session_ = gp::SessionState{};
        session_.phase = gp::SessionPhase::Playing;
        session_.doc_id = doc_id;
        session_.lease_held = true;
        session_.frames = 1ULL;
        last_scope_rc_ = scope;
        interactive_mode_.store(mode, std::memory_order_relaxed);
        clear_pending_settle_latch(/*count_cancel=*/false);
        pending_settle_from_fallback_ = false;
        pending_settle_repaint_ = false;
        expected_settle_off_ = nullptr;
        stop_stamp_ms_ = 0ULL;
        last_settle_reinv_ms_ = 0ULL;
        force_settle_reinv_sent_ = false;
        stats.last_phase.store(static_cast<uint32_t>(session_.phase), std::memory_order_relaxed);
    }
    void debug_invoke_fallback_to_stock_for_test(
        uint64_t doc_id, D3D11FlipPresenter& presenter, bool latch_for_doc,
        bool can_settle_this_paint, const void* settle_off, bool& out_expect_settle
    ) noexcept {
        fallback_to_stock(doc_id, presenter, latch_for_doc, can_settle_this_paint, settle_off, out_expect_settle);
    }
    bool debug_fallback_latched_for_test(uint64_t doc_id, bool is_playback, uint64_t now_ms) noexcept {
        return fallback_latched(doc_id, is_playback, now_ms);
    }
    uint64_t debug_stop_stamp_ms() const noexcept { return stop_stamp_ms_; }
    void debug_set_stop_stamp_ms_for_test(uint64_t ts) noexcept { stop_stamp_ms_ = ts; }
    void debug_set_last_settle_reinv_ms_for_test(uint64_t ts) noexcept { last_settle_reinv_ms_ = ts; }
};

} // namespace csp_turbo
