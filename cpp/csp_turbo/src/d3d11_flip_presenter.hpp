#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "anim_preview_turbo.hpp"
#include "composition_host.hpp"
#include "gpu_health.hpp"
#include "gpu_vram_exempt.hpp"
#include "canvas_mt_turbo.hpp"
#include "csp_symbol_table.hpp"
#include "topdown_frame_tracer.hpp"
#include "gpu_playback/gp_shaders_dxbc.hpp" // PR 2B: precompiled vp_ps_ + Color Profile Proofing (kVpProofPS)

namespace csp_turbo {

// ============================================================================
// ENGINE 72 (v3.7.41, Experimental): DirectComposition + D3D11 Hardware Flip-Model
// Viewport Presenter (exp_viewport_d3d11_flip)
//
// Eliminates Windows 11 GDI-redirection NtGdiBitBlt (~1.30ms single-threaded
// win32k copy + DWM redirection surface lock + irregular 165Hz frame pacing)
// on CSP's primary frame window by attaching an IDCompositionTarget with
// topmost = FALSE (Microsoft-specified z-order: ABOVE hwnd's own GDI surface,
// BEHIND all WS_CHILD HWNDs such as docked CSP-Turbo panels, WebViews, popups,
// floating palettes, dialogs, and hardware mouse/pen cursors!).
//
// Pipeline per ScreenBlitOffscreenToHDC on the tracked primary window:
//   1. Maintain a persistent GPU mirror texture (cli_w x cli_h, BGRA8,
//      D3D11_RESOURCE_MISC_GDI_COMPATIBLE) + ring of 3 D3D11_USAGE_STAGING
//      upload textures + triple-buffered DXGI_SWAP_EFFECT_FLIP_DISCARD swapchain
//      with DXGI_ALPHA_MODE_IGNORE.
//   2. On initial attach / resize: full-window 7-core AVX2 sync from CSP's
//      unified backing PWOffscreen -> tex_mirror_.
//   3. On every subsequent blit (pan/zoom, brush dab, palette/timeline update):
//      copy ONLY the clipped dirty rect (7-core MT >=1MPx, 1-core inline <1MPx)
//      directly into staging upload_tex_[slot] -> CopySubresourceRegion into
//      tex_mirror_ -> optional GDI overlay draw via IDXGISurface1::GetDC ONLY
//      when a HUD toast or Timeline ruler overlay overlaps -> GPU VRAM-to-VRAM
//      CopyResource(back_buf, tex_mirror_) (~0.04ms on RTX 5070) ->
//      Present1(0, 0, &pp) (~0.05ms CPU, zero VSync stall, true 165Hz Flip!).
//   4. On Turbo OFF, toggle OFF, hot-reload deactivate, or any unexpected format
//      / scale / device error: immediately SetRoot(nullptr) + Commit() + release
//      + InvalidateRect(hwnd, nullptr, FALSE) for instant clean GDI fallback!
// ============================================================================

struct D3D11FlipRect {
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;

    int32_t width()  const noexcept { return (x1 > x0) ? (x1 - x0) : 0; }
    int32_t height() const noexcept { return (y1 > y0) ? (y1 - y0) : 0; }
    int64_t area()   const noexcept { return static_cast<int64_t>(width()) * static_cast<int64_t>(height()); }
    bool    empty()  const noexcept { return x1 <= x0 || y1 <= y0; }
};

// Pure monitor-Hz clamping & VBlank pacer period helpers (matches real monitor refresh rate 30..540 Hz
// without clamping 60/75/100 Hz displays up to 120 Hz or adding +800 us drift onto 165 Hz fallback).
inline constexpr uint32_t clamp_monitor_refresh_hz(uint32_t mon_hz) noexcept {
    if (mon_hz < 30u)  return 60u;
    if (mon_hz > 540u) return 540u;
    return mon_hz;
}

inline constexpr uint64_t compute_vblank_pacer_period_us(uint32_t mon_hz) noexcept {
    return 1000000ULL / static_cast<uint64_t>(clamp_monitor_refresh_hz(mon_hz));
}

inline constexpr uint64_t compute_vblank_fallback_us(uint32_t mon_hz) noexcept {
    const uint64_t period_us = compute_vblank_pacer_period_us(mon_hz);
    return (period_us < 16667ULL) ? period_us : 16667ULL;
}

// Read-only diagnostic check for known third-party DXGI frame-limiter overlays loaded in-process.
// Never unhooks or modifies any external module; used strictly for telemetry and diagnostics.
inline const char* detect_external_frame_limiter_module() noexcept {
    if (GetModuleHandleW(L"framepacer.dll") != nullptr)  return "framepacer.dll";
    if (GetModuleHandleW(L"RTSSHooks64.dll") != nullptr) return "RTSSHooks64.dll";
    if (GetModuleHandleW(L"RTSSHooks.dll") != nullptr)   return "RTSSHooks.dll";
    if (GetModuleHandleW(L"SpecialK64.dll") != nullptr)  return "SpecialK64.dll";
    return nullptr;
}

// Pure testable upload-rect planner: clamps dirty rect to [0, min(ow, cli_w)] x [0, min(oh, cli_h)],
// expands to full window on initial sync/resize, and unions top HUD erase band when HUD active/expiring.
inline D3D11FlipRect compute_d3d11_upload_rect(
    int32_t req_x0, int32_t req_y0, int32_t req_x1, int32_t req_y1,
    int32_t ow, int32_t oh,
    int32_t cli_w, int32_t cli_h,
    bool    full_sync_needed,
    bool    need_top_hud_clean
) noexcept {
    const int32_t max_w = (ow < cli_w) ? ow : cli_w;
    const int32_t max_h = (oh < cli_h) ? oh : cli_h;
    if (max_w <= 0 || max_h <= 0) return D3D11FlipRect{};

    if (full_sync_needed) {
        return D3D11FlipRect{ 0, 0, max_w, max_h };
    }

    int32_t x0 = (req_x0 > 0) ? req_x0 : 0;
    int32_t y0 = (req_y0 > 0) ? req_y0 : 0;
    int32_t x1 = (req_x1 < max_w) ? req_x1 : max_w;
    int32_t y1 = (req_y1 < max_h) ? req_y1 : max_h;

    if (need_top_hud_clean) {
        const int32_t hud_h = (max_h < 96) ? max_h : 96;
        if (x1 <= x0 || y1 <= y0) {
            x0 = 0; y0 = 0; x1 = max_w; y1 = hud_h;
        } else {
            if (0 < x0) x0 = 0;
            if (0 < y0) y0 = 0;
            if (max_w > x1) x1 = max_w;
            if (hud_h > y1) y1 = hud_h;
        }
    }

    if (x1 <= x0 || y1 <= y0) return D3D11FlipRect{};
    return D3D11FlipRect{ x0, y0, x1, y1 };
}

// Pure testable primary-frame eligibility gate for D3D11/DirectComposition attachment.
// Rejects owned modal dialogs (Preferences, Shortcut Settings, New Canvas, Export),
// floating tool palettes (GW_OWNER != null / WS_EX_TOOLWINDOW), child HWNDs, and
// layered popups so they NEVER hijack DComp or cause teardown/recreate flicker loops!
inline bool is_d3d11_eligible_primary_window(
    HWND     hwnd,
    HWND     known_main_hwnd,
    LONG_PTR style,
    LONG_PTR exstyle,
    HWND     owner_hwnd
) noexcept {
    if (!hwnd) return false;
    if (known_main_hwnd != nullptr) {
        return hwnd == known_main_hwnd;
    }
    if ((style & WS_CHILD) != 0) return false;
    if ((exstyle & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) != 0) return false;
    if (owner_hwnd != nullptr) return false;
    return true;
}

struct D3D11FlipTimings {
    uint64_t prep_us    = 0;
    uint64_t copy_us    = 0;
    uint64_t present_us = 0;
    int64_t  area_px    = 0;
    bool     full_sync  = false;
    bool     used_gdi   = false;
    bool     used_gpu_vp = false;
    uint32_t gpu_vp_lines = 0;
    uint32_t dxgi_hr    = 0xFFFFFFFFu;
    uint32_t dxgi_p_cnt = 0;
    uint32_t dxgi_p_ref = 0;
    uint32_t dxgi_s_ref = 0;
    uint64_t dxgi_sqpc  = 0;
};

// ============================================================================
// ENGINE 72v2 (v3.7.52, Experimental): D3D11 Hardware GPU Direct Viewport
// Transform + Hardware Overlay Guide Renderer (Sub-ms Pan / Zoom / Rotate!)
// ============================================================================
struct GpuViewportFrameParams {
    bool     active         = false;
    bool     all_surround   = false;
    int32_t  clip_x0        = 0;
    int32_t  clip_y0        = 0;
    int32_t  clip_x1        = 0;
    int32_t  clip_y1        = 0;
    int32_t  origin_x       = 0;     // dst_cli_rc[0] - view_rc[0] (+dc_org); HiDPI: dst_cli_rc[0] + dc_org[0]
    int32_t  origin_y       = 0;     // dst_cli_rc[1] - view_rc[1] (+dc_org); HiDPI: dst_cli_rc[1] + dc_org[1]
    double   matrix6[6]{};           // [r15+0xC8]: view -> mip_level coords
    double   mip_scale      = 1.0;   // double(1 << mip_level)
    double   zoom_scale     = 1.0;
    int32_t  half_px_center = 1;
    int32_t  checker_sz     = 8;
    uint8_t  surround_rgb[3]{ 96, 96, 96 };
    uint8_t  checker_a_rgb[3]{ 255, 255, 255 };
    uint8_t  checker_b_rgb[3]{ 204, 204, 204 };
    void*    src_lvl0_off   = nullptr;
    int32_t  lvl0_w         = 0;
    int32_t  lvl0_h         = 0;
    uint64_t content_gen    = 0;
    uint64_t tile_seq       = 0;
    void*    window_off     = nullptr;
    static constexpr uint32_t kMaxOverlayOffs = 16u;
    struct OverlayOffSlot {
        void*   off        = nullptr;
        int32_t dx         = 0;
        int32_t dy         = 0;
        uint8_t opacity    = 255u;
        bool    composited = false;
    };
    OverlayOffSlot overlay_slots[kMaxOverlayOffs]{};
    uint32_t overlay_slot_count = 0u;
    bool     skip_unchanged_strips = false;
    uint64_t frame_hash     = 0;
    // Engine 82 (GPU Playback Renderer): external premultiplied RGBA8 canvas SRV (zero-copy!)
    ID3D11ShaderResourceView* external_canvas_srv = nullptr;
    int32_t                   ext_w               = 0;
    int32_t                   ext_h               = 0;
    bool                      is_playback_lease   = false;
    // Engine 82 PR 1B unified ViewMap inputs (defaults reproduce the 1.0-DPI full-canvas mapping exactly):
    double                    dpi_scale           = 1.0;  // dst_dc GetDpiScale(); view px = client px * dpi
    double                    view_bias_x         = 0.0;  // view_rc[0] when dpi_scale != 1.0
    double                    view_bias_y         = 0.0;
    int32_t                   ext_org_x           = 0;    // composite-LOD pixel of external texel (0, 0)
    int32_t                   ext_org_y           = 0;    // (= FrameWindow origin of the rendered frame)
    bool                      blank_white         = false; // renderer +0x1330: canvas area is plain white
    // Engine 82 PR 2B: Color Profile Proofing LUT (52^3 tetrahedral nodes, owned by the E82 engine's
    // VramLedger) applied by the precompiled vp_ps_ proof shader to the straight canvas RGB before the
    // checkerboard composite (Gate G5 C3 / N-4). Null = no proofing.
    ID3D11ShaderResourceView* proof_lut_srv       = nullptr;
    uint32_t                  proof_lut_n         = 0u;
    uint64_t                  proof_key           = 0ULL;  // certified LUT content hash (telemetry / parity)
    // Identity of the pixels behind external_canvas_srv: Engine 82 bumps it on every fresh render and keeps it on a
    // Same-Frame Reuse (0 = unknown, never treated as identical). Lets the presenter skip a redundant Present1.
    uint64_t                  render_seq          = 0ULL;

    int32_t find_overlay_slot(const void* off) const noexcept {
        if (!off) return -1;
        for (uint32_t i = 0; i < overlay_slot_count && i < kMaxOverlayOffs; ++i) {
            if (overlay_slots[i].off == off) return static_cast<int32_t>(i);
        }
        return -1;
    }
    int32_t add_overlay_slot(void* off) noexcept {
        if (!off) return -1;
        const int32_t ex = find_overlay_slot(off);
        if (ex >= 0) return ex;
        if (overlay_slot_count >= kMaxOverlayOffs) return -1;
        const uint32_t idx = overlay_slot_count++;
        overlay_slots[idx] = OverlayOffSlot{ off, 0, 0, 255u, false };
        return static_cast<int32_t>(idx);
    }
};

struct GpuRecordedOverlayLine {
    float    x0, y0, x1, y1;
    float    half_w;
    int32_t  cx0, cy0, cx1, cy1; // line's own clip_rc (in target_off coords)
    uint32_t rgba;               // R | (G<<8) | (B<<16) | (A<<24)
    void*    target_off;
    int32_t  thickness   = 1;     // CSP pixel thickness (plot_thick stamp count)
    uint32_t commit_pass = 0u;    // 0 = drawn straight onto target_off; else one CompositeRect pass id
    bool     is_int_line = false; // DrawOverlayIntLine (inclusive Bresenham) vs DrawOverlayLine (floor, end-exclusive)
};

// Exact pixel geometry of one recorded CSP overlay line in render-target pixels (D3D11 samples k + 0.5).
// Mirrors DrawOverlayLine (csp_line_floor_eps: pixel = floor(v + eps), end-exclusive major span) and
// DrawOverlayIntLine (inclusive endpoints, Bresenham ~ floor(v + 0.5)) plus CSP's asymmetric plot_thick stamp
// {N}, {N, N+1}, {N-1, N, N+1}, {N-1 .. N+2}: thickness t covers [N - (t-1)/2, N - (t-1)/2 + t).
// Axis-aligned lines resolve to an exact clipped pixel rect; diagonals to a minor-axis parallelogram whose
// per-column (X-major) / per-row (Y-major) coverage is exactly t pixels.
struct GpuOverlayLineGeom {
    bool    axis       = false; // true: [rx0, rx1) x [ry0, ry1) pixel rect
    bool    horizontal = false; // axis lines: X is the major axis
    int32_t rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
    float   qx[4]{};            // diagonal parallelogram corners (render-target pixels)
    float   qy[4]{};
};

inline int32_t gpu_overlay_floor_eps(double v) noexcept {
    return static_cast<int32_t>(std::floor(v + 1e-6));
}

// End-exclusive pixel bound of a [s, e] major-axis run (CSP: ix .. ix_end-1, plus ix_end when e > ix_end).
inline int32_t gpu_overlay_major_end(double s, double e) noexcept {
    const int32_t is = gpu_overlay_floor_eps(s);
    const int32_t ie = gpu_overlay_floor_eps(e);
    if (ie <= is) return is + 1;
    return (e - static_cast<double>(ie) > 1e-6) ? (ie + 1) : ie;
}

inline bool resolve_overlay_line_geom(
    const GpuRecordedOverlayLine& ln,
    int32_t                       ox,   // target -> render-target pixel offset (whole pixels)
    int32_t                       oy,
    GpuOverlayLineGeom&           out
) noexcept {
    out = GpuOverlayLineGeom{};
    const int32_t t = std::max<int32_t>(1, ln.thickness);
    const double sh = ln.is_int_line ? 0.5 : 0.0; // int coords name pixel centers
    double x0 = static_cast<double>(ln.x0) + sh, y0 = static_cast<double>(ln.y0) + sh;
    double x1 = static_cast<double>(ln.x1) + sh, y1 = static_cast<double>(ln.y1) + sh;
    const double dx = x1 - x0, dy = y1 - y0;
    const int32_t lo_off = (t - 1) / 2;
    if (std::fabs(dy) < 1e-4 || std::fabs(dx) < 1e-4) {
        const bool horiz = std::fabs(dy) < 1e-4; // degenerate dots stack vertically like CSP's (0, 1) step
        int32_t a0, a1, b0, b1;                  // a = major axis span, b = minor (thickness) span
        if (horiz) {
            a0 = gpu_overlay_floor_eps(std::min(x0, x1));
            a1 = gpu_overlay_major_end(std::min(x0, x1), std::max(x0, x1));
            b0 = gpu_overlay_floor_eps(0.5 * (y0 + y1)) - lo_off;
        } else {
            a0 = gpu_overlay_floor_eps(std::min(y0, y1));
            a1 = gpu_overlay_major_end(std::min(y0, y1), std::max(y0, y1));
            b0 = gpu_overlay_floor_eps(0.5 * (x0 + x1)) - lo_off;
        }
        b1 = b0 + t;
        int32_t rx0 = horiz ? a0 : b0, rx1 = horiz ? a1 : b1;
        int32_t ry0 = horiz ? b0 : a0, ry1 = horiz ? b1 : a1;
        rx0 = std::max(rx0, ln.cx0); ry0 = std::max(ry0, ln.cy0);
        rx1 = std::min(rx1, ln.cx1); ry1 = std::min(ry1, ln.cy1);
        if (rx1 <= rx0 || ry1 <= ry0) return false;
        out.axis = true;
        out.horizontal = horiz;
        out.rx0 = rx0 + ox; out.rx1 = rx1 + ox;
        out.ry0 = ry0 + oy; out.ry1 = ry1 + oy;
        return true;
    }
    // Diagonal: Liang-Barsky clip against the clip rect's pixel-edge box.
    double t0 = 0.0, t1 = 1.0;
    auto clip_edge = [&](double p_e, double q_e) noexcept -> bool {
        if (std::fabs(p_e) < 1e-12) return q_e >= 0.0;
        const double r = q_e / p_e;
        if (p_e < 0.0) { if (r > t1) return false; if (r > t0) t0 = r; }
        else           { if (r < t0) return false; if (r < t1) t1 = r; }
        return true;
    };
    if (!clip_edge(-dx, x0 - static_cast<double>(ln.cx0)) ||
        !clip_edge( dx, static_cast<double>(ln.cx1) - x0) ||
        !clip_edge(-dy, y0 - static_cast<double>(ln.cy0)) ||
        !clip_edge( dy, static_cast<double>(ln.cy1) - y0) || t1 <= t0) {
        return false;
    }
    const double cx0 = x0 + t0 * dx, cy0 = y0 + t0 * dy;
    const double cx1 = x0 + t1 * dx, cy1 = y0 + t1 * dy;
    // Minor-axis band [c - t/2, c + t/2]: c = eps (odd t) or 0.5 + eps (even t) reproduces floor(v + eps) and
    // the {N, N+1} even stamp; eps survives the rasterizer's 1/256 px vertex snap.
    constexpr double kBandEps = 1.0 / 128.0;
    const double c  = kBandEps + ((t & 1) ? 0.0 : 0.5);
    const double hb = 0.5 * static_cast<double>(t);
    const bool x_major = std::fabs(cx1 - cx0) >= std::fabs(cy1 - cy0);
    double sa, sb, ea, eb; // start / end in (major, minor)
    if (x_major) {
        if (cx1 >= cx0) { sa = cx0; sb = cy0; ea = cx1; eb = cy1; } else { sa = cx1; sb = cy1; ea = cx0; eb = cy0; }
    } else {
        if (cy1 >= cy0) { sa = cy0; sb = cx0; ea = cy1; eb = cx1; } else { sa = cy1; sb = cx1; ea = cy0; eb = cx0; }
    }
    const double slope = (ea - sa) > 1e-12 ? (eb - sb) / (ea - sa) : 0.0;
    const double m0 = static_cast<double>(gpu_overlay_floor_eps(sa));
    const double m1 = static_cast<double>(gpu_overlay_major_end(sa, ea));
    const double n0 = sb + (m0 - sa) * slope;
    const double n1 = sb + (m1 - sa) * slope;
    const double ma[4] = { m0, m0, m1, m1 };
    const double mn[4] = { n0 + c - hb, n0 + c + hb, n1 + c + hb, n1 + c - hb };
    for (int i = 0; i < 4; ++i) {
        const double px = x_major ? ma[i] : mn[i];
        const double py = x_major ? mn[i] : ma[i];
        out.qx[i] = static_cast<float>(px + static_cast<double>(ox));
        out.qy[i] = static_cast<float>(py + static_cast<double>(oy));
    }
    out.axis = false;
    return true;
}

struct GpuRecordedOverlayRect {
    int32_t  x0, y0, x1, y1;
    uint32_t rgba;
    void*    target_off;
    bool     on_window_off = false;
};

struct GpuRecordedOverlayText {
    float    x = 0.0f;
    float    y = 0.0f;
    int32_t  cx0 = -100000, cy0 = -100000, cx1 = 100000, cy1 = 100000;
    uint32_t rgba = 0xFFFFFFFFu; // R | (G<<8) | (B<<16) | (A<<24)
    uint32_t sprite_idx = 0u;
    uint64_t sprite_gen = 0ULL;
    void*    target_off = nullptr;
};

// Bug K (Issue #113): Decide whether PWCanvasGuideObjectView::Draw's m_dirty_rect (+0x264) and
// m_prev_drawn_bbox (+0x254) must be forced to full offscreen bounds.
struct GuideViewDirtyFixup {
    bool set_prev_full  = false;
    bool set_dirty_full = false;
};

inline GuideViewDirtyFixup compute_guide_view_dirty_fixup(
    bool          gpu_vp_active,
    const int32_t dirty_rc[4],
    bool          matches_dirty_ov,
    bool          matches_known_ov
) noexcept {
    GuideViewDirtyFixup out{};
    if (!gpu_vp_active) {
        if (matches_dirty_ov) {
            out.set_prev_full  = true;
            out.set_dirty_full = true;
        }
    } else if (matches_known_ov && dirty_rc &&
               (dirty_rc[0] >= dirty_rc[2] || dirty_rc[1] >= dirty_rc[3])) {
        out.set_dirty_full = true;
    }
    return out;
}

// Full-bounds guide view fixup: during active GPU VP, force empty m_prev_drawn_bbox to full (so CSP
// executes ClearRect and registers the overlay slot) AND expand partial m_dirty_rect to full offscreen
// bounds (so perspective ruler lines outside a partial dirty rect are never culled!).
inline GuideViewDirtyFixup compute_guide_view_dirty_fixup_full(
    bool          gpu_vp_active,
    const int32_t prev_rc[4],
    const int32_t dirty_rc[4],
    int32_t       ow,
    int32_t       oh,
    bool          matches_dirty_ov,
    bool          matches_known_ov
) noexcept {
    GuideViewDirtyFixup out{};
    if (!gpu_vp_active) {
        if (matches_dirty_ov) {
            out.set_prev_full  = true;
            out.set_dirty_full = true;
        }
    } else if (matches_known_ov && ow > 0 && oh > 0) {
        if (!prev_rc || prev_rc[0] >= prev_rc[2] || prev_rc[1] >= prev_rc[3]) {
            out.set_prev_full = true;
        }
        if (!dirty_rc || dirty_rc[0] >= dirty_rc[2] || dirty_rc[1] >= dirty_rc[3] ||
            dirty_rc[0] > 0 || dirty_rc[1] > 0 || dirty_rc[2] < ow || dirty_rc[3] < oh) {
            out.set_dirty_full = true;
        }
    }
    return out;
}

// Post-pan overlay ClearRect expansion guard: expand partial dirty rect to full (0, 0, ow, oh)
// only during guide-view draw, full-scope settle blit, or an already full-viewport clear.
inline bool should_expand_dirty_overlay_clear(
    bool          in_guide_view_draw,
    bool          expect_settle_blit,
    const int32_t rect[4],
    int32_t       ow,
    int32_t       oh
) noexcept {
    if (in_guide_view_draw || expect_settle_blit) return true;
    return rect && ow > 0 && oh > 0 &&
           (rect[2] - rect[0]) >= (ow - 64) &&
           (rect[3] - rect[1]) >= (oh - 64);
}

// Pure testable 4-strip perimeter splitter for `up \setminus inner`.
// Returns count of non-empty strips in [0..4].
inline int compute_d3d11_perimeter_strips(
    const D3D11FlipRect& up,
    const D3D11FlipRect& vp_clip,
    D3D11FlipRect        out_strips[4],
    D3D11FlipRect&       out_inner
) noexcept {
    const int32_t ix0 = (up.x0 > vp_clip.x0) ? up.x0 : vp_clip.x0;
    const int32_t iy0 = (up.y0 > vp_clip.y0) ? up.y0 : vp_clip.y0;
    const int32_t ix1 = (up.x1 < vp_clip.x1) ? up.x1 : vp_clip.x1;
    const int32_t iy1 = (up.y1 < vp_clip.y1) ? up.y1 : vp_clip.y1;
    if (ix0 >= ix1 || iy0 >= iy1) {
        out_inner = D3D11FlipRect{};
        if (!up.empty()) {
            out_strips[0] = up;
            return 1;
        }
        return 0;
    }
    out_inner = D3D11FlipRect{ ix0, iy0, ix1, iy1 };
    int n = 0;
    if (up.y0 < iy0) out_strips[n++] = D3D11FlipRect{ up.x0, up.y0, up.x1, iy0 };
    if (iy1 < up.y1) out_strips[n++] = D3D11FlipRect{ up.x0, iy1,   up.x1, up.y1 };
    if (up.x0 < ix0) out_strips[n++] = D3D11FlipRect{ up.x0, iy0,   ix0,   iy1 };
    if (ix1 < up.x1) out_strips[n++] = D3D11FlipRect{ ix1,   iy0,   up.x1, iy1 };
    return n;
}

// ============================================================================
// Engine 82 PR 1B: unified ViewMap (I-LEASE-SAFE, I-WINDOW)
//
// The ONE client -> canvas -> texture transform shared by compute_gpu_vp_canvas_aabb (visible tile
// window), render_gpu_viewport_to_mirror (vp_ps_ constant buffer) and the Engine 82 renderer:
//   view   = (client - origin) * dpi + view_bias + hc        (HiDPI convention verified by Smart Fill)
//   canvas = (matrix6 * view + post) * mip_scale             (composite-LOD pixels)
//   uv     = (canvas - ext_org) / ext_size                   (FrameWindow texel space)
// With dpi 1.0, zero bias and a full-canvas texture every value is bit-identical to the legacy math.
// ============================================================================
struct ViewMap {
    double  m[6]      { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 };
    double  ms        = 1.0;
    double  hc        = 0.5;
    double  post      = 0.0;
    double  dpi       = 1.0;
    double  bias_x    = 0.0;
    double  bias_y    = 0.0;
    int32_t origin_x  = 0;
    int32_t origin_y  = 0;
    int32_t canvas_w  = 0;  // composite-LOD canvas extent (bounds test)
    int32_t canvas_h  = 0;
    int32_t tex_org_x = 0;  // composite-LOD pixel of texel (0, 0)
    int32_t tex_org_y = 0;
    int32_t tex_w     = 0;  // texture extent used for UV normalization
    int32_t tex_h     = 0;

    static ViewMap from(const GpuViewportFrameParams& p) noexcept {
        ViewMap vm{};
        for (int i = 0; i < 6; ++i) vm.m[i] = p.matrix6[i];
        vm.ms        = p.mip_scale;
        vm.hc        = (p.half_px_center != 0) ? 0.5 : 0.0;
        // Bug D (verified @ CSP CVR_Ctor 0x142506B62 & ViewportBilinearResample 0x1434C4A80):
        // ViewMap always produces exact CSP canvas coords (post = 0.0) so bounds checks and
        // nearest-neighbor floor(u) never shift by 0.5 canvas px; D3D11 linear texel-center
        // bias is applied strictly to g_sam_tri via cb.checker_a[3]!
        vm.post      = 0.0;
        vm.dpi       = (p.dpi_scale > 0.0 && std::isfinite(p.dpi_scale)) ? p.dpi_scale : 1.0;
        vm.bias_x    = p.view_bias_x;
        vm.bias_y    = p.view_bias_y;
        vm.origin_x  = p.origin_x;
        vm.origin_y  = p.origin_y;
        vm.canvas_w  = p.lvl0_w;
        vm.canvas_h  = p.lvl0_h;
        const bool ext = (p.external_canvas_srv != nullptr || p.ext_w > 0) && p.ext_w > 0 && p.ext_h > 0;
        vm.tex_org_x = ext ? p.ext_org_x : 0;
        vm.tex_org_y = ext ? p.ext_org_y : 0;
        vm.tex_w     = ext ? p.ext_w : p.lvl0_w;
        vm.tex_h     = ext ? p.ext_h : p.lvl0_h;
        return vm;
    }

    // Client pixel coordinate (integer = pixel's top-left corner) -> composite-LOD canvas pixel.
    void client_to_canvas(double wx, double wy, double& u, double& v) const noexcept {
        const double vx = (wx - static_cast<double>(origin_x)) * dpi + bias_x + hc;
        const double vy = (wy - static_cast<double>(origin_y)) * dpi + bias_y + hc;
        u = (m[0] * vx + m[1] * vy + m[2] + post) * ms;
        v = (m[3] * vx + m[4] * vy + m[5] + post) * ms;
    }
    // d(canvas)/d(client) per axis (constant: the map is affine).
    double du_dx() const noexcept { return m[0] * ms * dpi; }
    double du_dy() const noexcept { return m[1] * ms * dpi; }
    double dv_dx() const noexcept { return m[3] * ms * dpi; }
    double dv_dy() const noexcept { return m[4] * ms * dpi; }
    // Largest composite-LOD texel step per client pixel (drives the trilinear mip count / apron).
    double texels_per_px() const noexcept {
        const double sx = std::hypot(du_dx(), dv_dx());
        const double sy = std::hypot(du_dy(), dv_dy());
        return (sx > sy) ? sx : sy;
    }
    bool in_canvas(double u, double v) const noexcept {
        return u >= 0.0 && v >= 0.0 && u < static_cast<double>(canvas_w) && v < static_cast<double>(canvas_h);
    }
    // Canvas pixel -> normalized texture coordinate inside the (FrameWindow) texture.
    void canvas_to_uv(double u, double v, double& s, double& t) const noexcept {
        s = (tex_w > 0) ? (u - static_cast<double>(tex_org_x)) / static_cast<double>(tex_w) : 0.0;
        t = (tex_h > 0) ? (v - static_cast<double>(tex_org_y)) / static_cast<double>(tex_h) : 0.0;
    }
};

// Compute the exact `src_off`-space pixel AABB covered by the viewport clip rect
// using the exact same affine mapping as `render_gpu_viewport_to_mirror` (plus a 2px
// filter-tap safety margin so bilinear/trilinear/rotated edges never sample unverified tiles).
inline D3D11FlipRect compute_gpu_vp_canvas_aabb(const GpuViewportFrameParams& p) noexcept {
    if (p.all_surround || p.lvl0_w <= 0 || p.lvl0_h <= 0 ||
        p.clip_x1 <= p.clip_x0 || p.clip_y1 <= p.clip_y0) {
        return D3D11FlipRect{};
    }
    const ViewMap vm = ViewMap::from(p);
    const double xs[2] = { static_cast<double>(p.clip_x0), static_cast<double>(p.clip_x1) };
    const double ys[2] = { static_cast<double>(p.clip_y0), static_cast<double>(p.clip_y1) };
    double min_u =  1e30, min_v =  1e30;
    double max_u = -1e30, max_v = -1e30;
    for (int iy = 0; iy < 2; ++iy) {
        for (int ix = 0; ix < 2; ++ix) {
            double u = 0.0, v = 0.0;
            vm.client_to_canvas(xs[ix], ys[iy], u, v);
            if (u < min_u) min_u = u;
            if (u > max_u) max_u = u;
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
        }
    }
    if (!std::isfinite(min_u) || !std::isfinite(min_v) ||
        !std::isfinite(max_u) || !std::isfinite(max_v)) {
        return D3D11FlipRect{ 0, 0, p.lvl0_w, p.lvl0_h };
    }
    const int32_t x0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(min_u)) - 2);
    const int32_t y0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(min_v)) - 2);
    const int32_t x1 = std::min<int32_t>(p.lvl0_w, static_cast<int32_t>(std::ceil(max_u)) + 2);
    const int32_t y1 = std::min<int32_t>(p.lvl0_h, static_cast<int32_t>(std::ceil(max_v)) + 2);
    if (x0 >= x1 || y0 >= y1) return D3D11FlipRect{};
    return D3D11FlipRect{ x0, y0, x1, y1 };
}

// Verified instruction-for-instruction against CSP's PWOffscreen::IsTileValid (0x143453EE0 -> 0x1434D1980):
// Each TileEntry (stride 0x48 = 72 bytes) is clean/composited iff its dirty rect [0x18..0x24] is empty
// (dirty_x0 >= dirty_x1 || dirty_y0 >= dirty_y1) AND bit 28 of flags [0x14] is 1!
inline bool csp_tile_entry_is_clean(const uint8_t* te) noexcept {
    if (!te) return false;
    const int32_t dx0 = *reinterpret_cast<const int32_t*>(te + 0x18);
    const int32_t dy0 = *reinterpret_cast<const int32_t*>(te + 0x1C);
    const int32_t dx1 = *reinterpret_cast<const int32_t*>(te + 0x20);
    const int32_t dy1 = *reinterpret_cast<const int32_t*>(te + 0x24);
    if (dx0 < dx1 && dy0 < dy1) return false;
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(te + 0x14);
    return ((flags >> 28) & 1u) != 0u;
}

struct CspOffscreenTileGrid {
    static constexpr size_t kTileEntryStride = 0x48u;
    int32_t        w       = 0;
    int32_t        h       = 0;
    int32_t        tw      = 0;
    int32_t        th      = 0;
    int32_t        shift_x = 0;
    int32_t        shift_y = 0;
    int32_t        tiles_x = 0;
    int32_t        tiles_y = 0;
    const uint8_t* vec_beg = nullptr;
    size_t         n_tiles = 0;

    bool is_tile_clean(int32_t tx, int32_t ty) const noexcept {
        if (!vec_beg || tx < 0 || ty < 0 || tx >= tiles_x || ty >= tiles_y) return false;
        const size_t idx = static_cast<size_t>(ty) * static_cast<size_t>(tiles_x) + static_cast<size_t>(tx);
        if (idx >= n_tiles) return false;
        return csp_tile_entry_is_clean(vec_beg + idx * kTileEntryStride);
    }

    bool rect_all_clean(const D3D11FlipRect& rc) const noexcept {
        if (rc.empty()) return true;
        if (!vec_beg || w <= 0 || h <= 0 || tw <= 0 || th <= 0) return false;
        const int32_t x0 = std::max<int32_t>(0, rc.x0);
        const int32_t y0 = std::max<int32_t>(0, rc.y0);
        const int32_t x1 = std::min<int32_t>(w, rc.x1);
        const int32_t y1 = std::min<int32_t>(h, rc.y1);
        if (x0 >= x1 || y0 >= y1) return true;
        const int32_t tx0 = x0 >> shift_x;
        const int32_t tx1 = (x1 - 1) >> shift_x;
        const int32_t ty0 = y0 >> shift_y;
        const int32_t ty1 = (y1 - 1) >> shift_y;
        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                if (!is_tile_clean(tx, ty)) return false;
            }
        }
        return true;
    }
};

// Pure testable per-tile GPU upload bitset (covers up to 8192x8192 even at 64x64 tiles = 16384 bits = 2 KB).
struct GpuCanvasTileTracker {
    static constexpr uint32_t kMaxTiles = 16384u;
    static constexpr uint32_t kWords    = kMaxTiles / 64u;

    int32_t  w  = 0;
    int32_t  h  = 0;
    int32_t  tw = 0;
    int32_t  th = 0;
    int32_t  nx = 0;
    int32_t  ny = 0;
    uint64_t bits[kWords]{};

    void reset(int32_t img_w, int32_t img_h, int32_t tile_w, int32_t tile_h) noexcept {
        w = img_w; h = img_h; tw = tile_w; th = tile_h;
        nx = (img_w > 0 && tile_w > 0) ? ((img_w + tile_w - 1) / tile_w) : 0;
        ny = (img_h > 0 && tile_h > 0) ? ((img_h + tile_h - 1) / tile_h) : 0;
        std::memset(bits, 0, sizeof(bits));
    }

    void clear_all() noexcept {
        std::memset(bits, 0, sizeof(bits));
    }

    bool valid_dims() const noexcept {
        return w > 0 && h > 0 && tw > 0 && th > 0 && nx > 0 && ny > 0 &&
               (static_cast<uint64_t>(nx) * static_cast<uint64_t>(ny) <= kMaxTiles);
    }

    bool is_tile_uploaded(int32_t tx, int32_t ty) const noexcept {
        if (tx < 0 || ty < 0 || tx >= nx || ty >= ny) return false;
        const uint32_t idx = static_cast<uint32_t>(ty * nx + tx);
        if (idx >= kMaxTiles) return false;
        return ((bits[idx >> 6] >> (idx & 63u)) & 1ULL) != 0ULL;
    }

    void mark_tile_uploaded(int32_t tx, int32_t ty) noexcept {
        if (tx < 0 || ty < 0 || tx >= nx || ty >= ny) return;
        const uint32_t idx = static_cast<uint32_t>(ty * nx + tx);
        if (idx < kMaxTiles) bits[idx >> 6] |= (1ULL << (idx & 63u));
    }

    void clear_tile(int32_t tx, int32_t ty) noexcept {
        if (tx < 0 || ty < 0 || tx >= nx || ty >= ny) return;
        const uint32_t idx = static_cast<uint32_t>(ty * nx + tx);
        if (idx < kMaxTiles) bits[idx >> 6] &= ~(1ULL << (idx & 63u));
    }

    bool rect_all_uploaded(const D3D11FlipRect& rc) const noexcept {
        if (rc.empty()) return true;
        if (!valid_dims()) return false;
        const int32_t x0 = std::max<int32_t>(0, rc.x0);
        const int32_t y0 = std::max<int32_t>(0, rc.y0);
        const int32_t x1 = std::min<int32_t>(w, rc.x1);
        const int32_t y1 = std::min<int32_t>(h, rc.y1);
        if (x0 >= x1 || y0 >= y1) return true;
        const int32_t tx0 = x0 / tw;
        const int32_t tx1 = (x1 - 1) / tw;
        const int32_t ty0 = y0 / th;
        const int32_t ty1 = (y1 - 1) / th;
        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                if (!is_tile_uploaded(tx, ty)) return false;
            }
        }
        return true;
    }

    uint32_t count_uploaded() const noexcept {
        uint32_t total = 0u;
        for (uint32_t i = 0; i < kWords; ++i) {
            uint64_t v = bits[i];
            while (v) { v &= (v - 1ULL); ++total; }
        }
        return total;
    }
};

inline bool read_csp_offscreen_tile_grid(const void* off, CspOffscreenTileGrid& out) noexcept {
    out = CspOffscreenTileGrid{};
    if (!off) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(off);
    const int32_t w       = *reinterpret_cast<const int32_t*>(base + 0x60);
    const int32_t h       = *reinterpret_cast<const int32_t*>(base + 0x64);
    const int32_t tiles_x = *reinterpret_cast<const int32_t*>(base + 0x90);
    const int32_t tw      = *reinterpret_cast<const int32_t*>(base + 0xC0);
    const int32_t th      = *reinterpret_cast<const int32_t*>(base + 0xC4);
    const int32_t shift_x = *reinterpret_cast<const int32_t*>(base + 0xC8);
    const int32_t shift_y = *reinterpret_cast<const int32_t*>(base + 0xCC);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
        tw < 64 || th < 64 || shift_x < 6 || shift_x > 12 || shift_y < 6 || shift_y > 12) {
        return false;
    }
    if (tw != (1 << shift_x) || th != (1 << shift_y)) return false;
    const int32_t expect_nx = (w + tw - 1) >> shift_x;
    const int32_t expect_ny = (h + th - 1) >> shift_y;
    if (tiles_x != expect_nx || expect_nx <= 0 || expect_ny <= 0) return false;
    if (static_cast<uint64_t>(expect_nx) * static_cast<uint64_t>(expect_ny) > GpuCanvasTileTracker::kMaxTiles) {
        return false;
    }
    const uint8_t* vec_beg = *reinterpret_cast<const uint8_t* const*>(base + 0x100);
    const uint8_t* vec_end = *reinterpret_cast<const uint8_t* const*>(base + 0x108);
    if (!vec_beg || vec_end <= vec_beg) return false;
    const size_t span = static_cast<size_t>(vec_end - vec_beg);
    if ((span % CspOffscreenTileGrid::kTileEntryStride) != 0u) return false;
    const size_t n_tiles = span / CspOffscreenTileGrid::kTileEntryStride;
    if (n_tiles < static_cast<size_t>(expect_nx) * static_cast<size_t>(expect_ny)) return false;

    out.w       = w;
    out.h       = h;
    out.tw      = tw;
    out.th      = th;
    out.shift_x = shift_x;
    out.shift_y = shift_y;
    out.tiles_x = expect_nx;
    out.tiles_y = expect_ny;
    out.vec_beg = vec_beg;
    out.n_tiles = n_tiles;
    return true;
}

using D3D11FlipGdiOverlayFn = void(*)(HDC surf_dc, HWND hwnd, const RECT& dirty_rc, void* user_ctx);

class D3D11FlipPresenter {
public:
    static constexpr uint32_t kStagingCount = 3u;
    static constexpr int32_t  kMaxBands     = 12;

    void init(uint8_t* exe_base) noexcept {
        if (!exe_base) return;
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
        fn_acc_alpha_  = +[](void* a) -> uint8_t* { return *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x68); };
    }

    bool has_gpu_vp_ready() const noexcept {
        return dev_ != nullptr && ctx_ != nullptr && tex_mirror_rtv_ != nullptr &&
               vp_vs_ != nullptr && vp_ps_ != nullptr && line_vs_ != nullptr && line_ps_ != nullptr;
    }

    void invalidate_canvas_cache() noexcept {
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            canvas_slots_[i].content_gen = 0;
            canvas_slots_[i].tiles.clear_all();
        }
    }

    bool has_cached_canvas_tex(
        void*                lvl_off,
        int32_t              w,
        int32_t              h,
        uint64_t             content_gen,
        const D3D11FlipRect& vis_rc
    ) const noexcept {
        if (!lvl_off || w <= 0 || h <= 0 || content_gen == 0) return false;
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            const auto& s = canvas_slots_[i];
            if (s.srv && s.src_off == lvl_off && s.w == w && s.h == h && s.content_gen == content_gen) {
                return s.tiles.rect_all_uploaded(vis_rc);
            }
        }
        return false;
    }

    static void copy_tile_bgra_premul(
        const uint8_t* rgb,
        int32_t        rgb_stride,
        const uint8_t* alp,
        int32_t        alpha_stride,
        bool           has_alpha,
        uint32_t*      dst_base,
        int32_t        dst_stride_px,
        int32_t        rw,
        int32_t        rh
    ) noexcept {
        for (int32_t row = 0; row < rh; ++row) {
            const uint32_t* srow = reinterpret_cast<const uint32_t*>(rgb + static_cast<size_t>(row) * rgb_stride);
            uint32_t* drow = dst_base + static_cast<size_t>(row) * static_cast<size_t>(dst_stride_px);
            if (!has_alpha) {
                int32_t x = 0;
                const __m256i v_ff = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
                for (; x + 8 <= rw; x += 8) {
                    __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(srow + x));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(drow + x), _mm256_or_si256(v, v_ff));
                }
                for (; x < rw; ++x) drow[x] = srow[x] | 0xFF000000u;
            } else {
                const uint8_t* arow = alp + static_cast<size_t>(row) * alpha_stride;
                bool all_ff = true;
                int32_t k = 0;
                const __m256i v_allff = _mm256_set1_epi8(-1);
                for (; k + 32 <= rw; k += 32) {
                    __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(arow + k));
                    if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, v_allff)) != -1) { all_ff = false; break; }
                }
                if (all_ff) {
                    for (; k < rw; ++k) if (arow[k] != 0xFFu) { all_ff = false; break; }
                }
                if (all_ff) {
                    int32_t x = 0;
                    const __m256i v_ff = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
                    for (; x + 8 <= rw; x += 8) {
                        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(srow + x));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(drow + x), _mm256_or_si256(v, v_ff));
                    }
                    for (; x < rw; ++x) drow[x] = srow[x] | 0xFF000000u;
                } else {
                    for (int32_t x = 0; x < rw; ++x) {
                        const uint32_t a = arow[x];
                        if (a == 0u) { drow[x] = 0u; continue; }
                        const uint32_t p = srow[x];
                        if (a == 255u) { drow[x] = p | 0xFF000000u; continue; }
                        const uint32_t b = (((p & 0xFFu) * a + 127u) / 255u);
                        const uint32_t g = ((((p >> 8) & 0xFFu) * a + 127u) / 255u);
                        const uint32_t r = ((((p >> 16) & 0xFFu) * a + 127u) / 255u);
                        drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
                    }
                }
            }
        }
    }

    // Upload CSP's composited mip-level PWOffscreen into a hardware-mipmapped GPU texture slot.
    // v3.7.56: NEVER uploads dirty/uncomposited off-screen tiles! Tracks per-tile uploaded-clean
    // bits via GpuCanvasTileTracker; incremental pan-misses upload ONLY newly-clean visible tiles!
    template <typename PoolT>
    bool ensure_canvas_tex_uploaded(
        void*                lvl_off,
        uint64_t             content_gen,
        const D3D11FlipRect& vis_rc,
        bool                 force_refresh_vis,
        PoolT&               pool,
        uint32_t             max_threads
    ) noexcept {
        if (!dev_ || !ctx_ || !lvl_off || content_gen == 0 || !fn_get_w_ || !fn_get_h_ ||
            !fn_get_tile_w_ || !fn_get_tile_h_ || !fn_get_bpc_ || !fn_acc_ctor_ || !fn_acc_dtor_ ||
            !fn_acc_lock_ || !fn_acc_move_ || !fn_acc_rgb_ || g_in_parallel_for) {
            return false;
        }
        if (fn_get_bpc_(lvl_off) != 1 || !CanvasMtTurboEngine::offscreen_has_no_locks(lvl_off)) {
            return false;
        }
        CspOffscreenTileGrid grid{};
        if (!read_csp_offscreen_tile_grid(lvl_off, grid)) {
            return false;
        }
        const int32_t w  = grid.w;
        const int32_t h  = grid.h;
        const int32_t tw = grid.tw;
        const int32_t th = grid.th;

        // Fast incremental path: slot already holds this (lvl_off, w, h, content_gen)!
        // Upload ONLY newly-clean (or force-refreshed) tiles intersecting vis_rc (~0.05ms)!
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            auto& s = canvas_slots_[i];
            if (s.srv && s.tex && s.src_off == lvl_off && s.w == w && s.h == h &&
                s.content_gen == content_gen && s.tiles.tw == tw && s.tiles.th == th) {
                if (vis_rc.empty()) {
                    s.last_use = ++canvas_lru_clock_;
                    return true;
                }
                const int32_t vx0 = std::max<int32_t>(0, vis_rc.x0);
                const int32_t vy0 = std::max<int32_t>(0, vis_rc.y0);
                const int32_t vx1 = std::min<int32_t>(w, vis_rc.x1);
                const int32_t vy1 = std::min<int32_t>(h, vis_rc.y1);
                if (vx0 >= vx1 || vy0 >= vy1) {
                    s.last_use = ++canvas_lru_clock_;
                    return true;
                }
                const int32_t tx0 = vx0 >> grid.shift_x;
                const int32_t tx1 = (vx1 - 1) >> grid.shift_x;
                const int32_t ty0 = vy0 >> grid.shift_y;
                const int32_t ty1 = (vy1 - 1) >> grid.shift_y;

                int32_t need_cnt = 0;
                int32_t bx0 = w, by0 = h, bx1 = 0, by1 = 0;
                for (int32_t ty = ty0; ty <= ty1; ++ty) {
                    for (int32_t tx = tx0; tx <= tx1; ++tx) {
                        const bool clean_now = grid.is_tile_clean(tx, ty);
                        if (!clean_now) {
                            s.tiles.clear_tile(tx, ty);
                        } else if (!s.tiles.is_tile_uploaded(tx, ty) || force_refresh_vis) {
                            ++need_cnt;
                            const int32_t ix0 = tx * tw;
                            const int32_t iy0 = ty * th;
                            const int32_t ix1 = std::min<int32_t>(ix0 + tw, w);
                            const int32_t iy1 = std::min<int32_t>(iy0 + th, h);
                            if (ix0 < bx0) bx0 = ix0;
                            if (iy0 < by0) by0 = iy0;
                            if (ix1 > bx1) bx1 = ix1;
                            if (iy1 > by1) by1 = iy1;
                        }
                    }
                }
                if (need_cnt == 0) {
                    s.last_use = ++canvas_lru_clock_;
                    return s.tiles.rect_all_uploaded(vis_rc);
                }

                const size_t tile_px = static_cast<size_t>(tw) * static_cast<size_t>(th);
                if (tile_stage_buf_.size() < tile_px) {
            try { tile_stage_buf_.resize(tile_px); } catch (...) { return false; }
        }

                const int32_t lock_rc[4] = { bx0, by0, bx1, by1 };
                alignas(16) uint8_t acc[0x180]{};
                fn_acc_ctor_(acc, lvl_off);
                if (fn_acc_lock_(acc, 0, lock_rc) == 0) {
                    fn_acc_dtor_(acc);
                    return false;
                }
                const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
                bool ok = true;
                uint32_t uploaded_any = 0u;
                for (int32_t ty = ty0; ty <= ty1 && ok; ++ty) {
                    const int32_t iy0 = ty * th;
                    const int32_t iy1 = std::min<int32_t>(iy0 + th, h);
                    const int32_t rh  = iy1 - iy0;
                    if (rh <= 0) continue;
                    for (int32_t tx = tx0; tx <= tx1; ++tx) {
                        if (!grid.is_tile_clean(tx, ty)) continue;
                        if (s.tiles.is_tile_uploaded(tx, ty) && !force_refresh_vis) continue;
                        const int32_t ix0 = tx * tw;
                        const int32_t ix1 = std::min<int32_t>(ix0 + tw, w);
                        const int32_t rw  = ix1 - ix0;
                        if (rw <= 0) continue;
                        if (fn_acc_move_(acc, ix0, iy0) == 0) { ok = false; break; }
                        const uint8_t* rgb = fn_acc_rgb_(acc);
                        const uint8_t* alp = fn_acc_alpha_ ? fn_acc_alpha_(acc) : nullptr;
                        if (!rgb || cur->rgb_bpp != 4 || cur->rgb_stride < rw * 4) {
                            std::memset(tile_stage_buf_.data(), 0, static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u);
                        } else {
                            const bool has_alpha = (alp != nullptr && cur->alpha_bpp == 1 && cur->alpha_stride >= rw);
                            copy_tile_bgra_premul(
                                rgb, cur->rgb_stride, alp, cur->alpha_stride, has_alpha,
                                tile_stage_buf_.data(), rw, rw, rh);
                        }
                        D3D11_BOX box{
                            static_cast<UINT>(ix0), static_cast<UINT>(iy0), 0u,
                            static_cast<UINT>(ix1), static_cast<UINT>(iy1), 1u
                        };
                        ctx_->UpdateSubresource(s.tex, 0u, &box, tile_stage_buf_.data(), static_cast<UINT>(rw) * 4u, 0u);
                        s.tiles.mark_tile_uploaded(tx, ty);
                        ++uploaded_any;
                    }
                }
                fn_acc_dtor_(acc);
                if (!ok) return false;
                if (uploaded_any > 0u) {
                    ctx_->GenerateMips(s.srv);
                    gpu_vp_uploads_.fetch_add(1, std::memory_order_relaxed);
                }
                s.last_use = ++canvas_lru_clock_;
                return s.tiles.rect_all_uploaded(vis_rc);
            }
        }

        // Cold / new-generation upload: snapshot CSP's per-tile clean mask BEFORE gathering
        // so uncomposited/dirty off-screen tiles are NEVER read or marked uploaded!
        GpuCanvasTileTracker clean_mask{};
        clean_mask.reset(w, h, tw, th);
        for (int32_t ty = 0; ty < grid.tiles_y; ++ty) {
            for (int32_t tx = 0; tx < grid.tiles_x; ++tx) {
                if (grid.is_tile_clean(tx, ty)) {
                    clean_mask.mark_tile_uploaded(tx, ty);
                }
            }
        }

        const size_t need_px = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (canvas_stage_buf_.size() < need_px) {
            try { canvas_stage_buf_.resize(need_px); } catch (...) { return false; }
        }
        uint32_t* dst_bits = canvas_stage_buf_.data();

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        int32_t nb = 1;
        if (static_cast<int64_t>(need_px) < 524288LL || max_threads <= 1u) {
            by0[0] = 0; by1[0] = h;
        } else {
            const uint32_t phys_cap = std::min<uint32_t>(detect_physical_core_count(), static_cast<uint32_t>(kMaxBands));
            const int32_t req_b = static_cast<int32_t>(std::min<uint32_t>(max_threads, phys_cap));
            nb = split_tile_aligned_bands(0, h, th, req_b, by0, by1);
            if (nb < 1) { nb = 1; by0[0] = 0; by1[0] = h; }
        }

        struct GatherCtx {
            AccCtorFn fn_ctor;
            AccDtorFn fn_dtor;
            AccLockFn fn_lock;
            AccMoveFn fn_move;
            AccRgbFn  fn_rgb;
            AccRgbFn  fn_alpha;
            void*     off;
            uint32_t* dst;
            int32_t   w, tw, th;
            const int32_t* by0;
            const int32_t* by1;
            const GpuCanvasTileTracker* clean_mask;
            std::atomic<int32_t> abort_flag{0};
        } gctx{ fn_acc_ctor_, fn_acc_dtor_, fn_acc_lock_, fn_acc_move_, fn_acc_rgb_, fn_acc_alpha_,
                lvl_off, dst_bits, w, tw, th, by0, by1, &clean_mask };

        auto gather_band = [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<GatherCtx*>(p);
            if (c->abort_flag.load(std::memory_order_relaxed) != 0) return;
            const int32_t band_y0 = c->by0[idx];
            const int32_t band_y1 = c->by1[idx];
            const int32_t lock_rc[4] = { 0, band_y0, c->w, band_y1 };

            alignas(16) uint8_t acc[0x180]{};
            c->fn_ctor(acc, c->off);
            if (c->fn_lock(acc, 0, lock_rc) == 0) {
                c->abort_flag.store(1, std::memory_order_relaxed);
                c->fn_dtor(acc);
                return;
            }
            const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
            const int32_t tx_last = (c->w - 1) / c->tw;
            const int32_t ty_first = band_y0 / c->th;
            const int32_t ty_last  = (band_y1 - 1) / c->th;

            for (int32_t ty = ty_first; ty <= ty_last; ++ty) {
                const int32_t tile_y0 = ty * c->th;
                const int32_t iy0 = (tile_y0 > band_y0) ? tile_y0 : band_y0;
                const int32_t iy1 = (tile_y0 + c->th < band_y1) ? (tile_y0 + c->th) : band_y1;
                const int32_t rh  = iy1 - iy0;
                if (rh <= 0) continue;
                for (int32_t tx = 0; tx <= tx_last; ++tx) {
                    const int32_t ix0 = tx * c->tw;
                    const int32_t ix1 = (ix0 + c->tw < c->w) ? (ix0 + c->tw) : c->w;
                    const int32_t rw  = ix1 - ix0;
                    if (rw <= 0) continue;
                    // Never read dirty/uncomposited off-screen tiles into VRAM!
                    if (!c->clean_mask->is_tile_uploaded(tx, ty)) {
                        for (int32_t row = 0; row < rh; ++row) {
                            std::memset(c->dst + static_cast<size_t>(iy0 + row) * c->w + ix0, 0, static_cast<size_t>(rw) * 4u);
                        }
                        continue;
                    }
                    if (c->fn_move(acc, ix0, iy0) == 0) {
                        c->abort_flag.store(1, std::memory_order_relaxed);
                        c->fn_dtor(acc);
                        return;
                    }
                    const uint8_t* rgb = c->fn_rgb(acc);
                    const uint8_t* alp = c->fn_alpha ? c->fn_alpha(acc) : nullptr;
                    if (!rgb || cur->rgb_bpp != 4 || cur->rgb_stride < rw * 4) {
                        for (int32_t row = 0; row < rh; ++row) {
                            std::memset(c->dst + static_cast<size_t>(iy0 + row) * c->w + ix0, 0, static_cast<size_t>(rw) * 4u);
                        }
                        continue;
                    }
                    const bool has_alpha = (alp != nullptr && cur->alpha_bpp == 1 && cur->alpha_stride >= rw);
                    copy_tile_bgra_premul(
                        rgb, cur->rgb_stride, alp, cur->alpha_stride, has_alpha,
                        c->dst + static_cast<size_t>(iy0) * c->w + ix0, c->w, rw, rh);
                }
            }
            c->fn_dtor(acc);
        };

        if (nb >= 2) pool.dispatch(nb, gather_band, &gctx, max_threads);
        else gather_band(&gctx, 0);
        if (gctx.abort_flag.load(std::memory_order_relaxed) != 0) return false;

        // Pick matching-size slot or LRU slot
        uint32_t pick = 0u;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            if (canvas_slots_[i].src_off == lvl_off) { pick = i; break; }
            if (!canvas_slots_[i].tex) { pick = i; break; }
            if (canvas_slots_[i].last_use < oldest) { oldest = canvas_slots_[i].last_use; pick = i; }
        }
        auto& slot = canvas_slots_[pick];
        if (!slot.tex || slot.w != w || slot.h != h) {
            if (slot.srv) { slot.srv->Release(); slot.srv = nullptr; }
            if (slot.tex) { slot.tex->Release(); slot.tex = nullptr; }
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = static_cast<UINT>(w);
            td.Height           = static_cast<UINT>(h);
            td.MipLevels        = 0u; // Full hardware mip chain!
            td.ArraySize        = 1u;
            td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1u;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags        = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &slot.tex);
            if (FAILED(hr) || !slot.tex) {
                handle_device_lost_hr(hr);
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format                    = DXGI_FORMAT_B8G8R8A8_UNORM;
            srvd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MostDetailedMip = 0u;
            srvd.Texture2D.MipLevels       = static_cast<UINT>(-1);
            hr = dev_->CreateShaderResourceView(slot.tex, &srvd, &slot.srv);
            if (FAILED(hr) || !slot.srv) {
                slot.tex->Release(); slot.tex = nullptr;
                handle_device_lost_hr(hr);
                return false;
            }
        }
        ctx_->UpdateSubresource(slot.tex, 0u, nullptr, dst_bits, static_cast<UINT>(w) * 4u, 0u);
        ctx_->GenerateMips(slot.srv);
        slot.src_off     = lvl_off;
        slot.w           = w;
        slot.h           = h;
        slot.content_gen = content_gen;
        slot.last_use    = ++canvas_lru_clock_;
        slot.tiles       = clean_mask;
        gpu_vp_uploads_.fetch_add(1, std::memory_order_relaxed);
        return slot.tiles.rect_all_uploaded(vis_rc);
    }

    void begin_gpu_vp_overlay_capture() noexcept {
        recorded_lines_.clear();
        recorded_rects_.clear();
        recorded_texts_.clear();
    }

    // Purge any uncommitted lines/rects/texts previously recorded onto an overlay offscreen when CSP re-clears
    // that slot within the same WM_PAINT pass, preserving any earlier passes already committed onto window_off.
    void purge_gpu_overlay_slot(void* target_off) noexcept {
        if (!target_off) return;
        recorded_lines_.erase(
            std::remove_if(recorded_lines_.begin(), recorded_lines_.end(),
                           [target_off](const GpuRecordedOverlayLine& ln) { return ln.target_off == target_off; }),
            recorded_lines_.end());
        recorded_rects_.erase(
            std::remove_if(recorded_rects_.begin(), recorded_rects_.end(),
                           [target_off](const GpuRecordedOverlayRect& rc) { return rc.target_off == target_off; }),
            recorded_rects_.end());
        recorded_texts_.erase(
            std::remove_if(recorded_texts_.begin(), recorded_texts_.end(),
                           [target_off](const GpuRecordedOverlayText& tx) { return tx.target_off == target_off; }),
            recorded_texts_.end());
    }

    // Bug J (Issue #113): Bake & commit all uncommitted overlay lines/rects targeting `src_off` onto
    // `window_off` at the moment CSP calls PWOffscreen::CompositeRect(window_off, ..., src_off, ..., opacity).
    // 1. Deduplicates identical uncommitted segments on `src_off` (keeping the latest) to match CSP's
    //    overwrite rasterization onto its scratch overlay buffer instead of double-blending overlapping edges.
    // 2. Bakes (dx, dy), composite dst clip rect, and exact CSP 0..256 opacity (`(a * op) >> 8`), and
    //    reassigns `target_off = window_off` so reusing `src_off` in a subsequent ClearRect/CompositeRect
    //    pass within the same frame neither erases this pass nor overwrites its opacity!
    void commit_gpu_overlay_slot(
        void*   src_off,
        int32_t dx,
        int32_t dy,
        int32_t dst_x0,
        int32_t dst_y0,
        int32_t dst_x1,
        int32_t dst_y1,
        int32_t opacity_256,
        void*   window_off
    ) noexcept {
        if (!src_off || !window_off || src_off == window_off) return;
        if (opacity_256 <= 0 || dst_x1 <= dst_x0 || dst_y1 <= dst_y0) {
            purge_gpu_overlay_slot(src_off);
            return;
        }
        auto scale_alpha = [opacity_256](uint32_t a0) noexcept -> uint32_t {
            if (opacity_256 >= 256) return a0;
            return (a0 * static_cast<uint32_t>(opacity_256)) >> 8;
        };

        // 1. Deduplicate identical uncommitted lines on src_off: CSP overwrites its scratch overlay, so a segment
        // whose clip rect is covered by an identical segment's clip rect (same endpoints, color, thickness, kind)
        // is dropped regardless of sub-clip; equal clips keep the LAST occurrence. Partially overlapping
        // collinear spans are unioned at render time (resolve_overlay_lines_for_render) per commit pass.
        // Include RGBA color so contrasting outline + core segments at identical endpoints are preserved.
        auto same_seg = [](const GpuRecordedOverlayLine& a, const GpuRecordedOverlayLine& b) noexcept -> bool {
            if (a.rgba != b.rgba || a.thickness != b.thickness || a.is_int_line != b.is_int_line) return false;
            const bool fwd = (std::fabs(a.x0 - b.x0) < 0.01f && std::fabs(a.y0 - b.y0) < 0.01f &&
                              std::fabs(a.x1 - b.x1) < 0.01f && std::fabs(a.y1 - b.y1) < 0.01f);
            const bool rev = (std::fabs(a.x0 - b.x1) < 0.01f && std::fabs(a.y0 - b.y1) < 0.01f &&
                              std::fabs(a.x1 - b.x0) < 0.01f && std::fabs(a.y1 - b.y0) < 0.01f);
            return fwd || rev;
        };
        auto clip_covers = [](const GpuRecordedOverlayLine& o, const GpuRecordedOverlayLine& in) noexcept -> bool {
            return o.cx0 <= in.cx0 && o.cy0 <= in.cy0 && o.cx1 >= in.cx1 && o.cy1 >= in.cy1;
        };
        uint32_t pass_id = ++overlay_commit_seq_;
        if (pass_id == 0u) pass_id = ++overlay_commit_seq_;
        const size_t n_lines = recorded_lines_.size();
        size_t w_line = 0u;
        for (size_t i = 0u; i < n_lines; ++i) {
            auto ln = recorded_lines_[i];
            if (ln.target_off != src_off) {
                recorded_lines_[w_line++] = ln;
                continue;
            }
            bool shadowed = false;
            for (size_t j = 0u; j < n_lines; ++j) {
                if (j == i) continue;
                const auto& o = recorded_lines_[j];
                if (o.target_off != src_off || !same_seg(ln, o) || !clip_covers(o, ln)) continue;
                if (j > i || !clip_covers(ln, o)) {
                    shadowed = true;
                    break;
                }
            }
            if (shadowed) continue;

            const uint32_t a0 = (ln.rgba >> 24) & 0xFFu;
            const uint32_t a1 = scale_alpha(a0);
            if (a1 == 0u) continue;
            const int32_t ncx0 = std::max<int32_t>(ln.cx0 + dx, dst_x0);
            const int32_t ncy0 = std::max<int32_t>(ln.cy0 + dy, dst_y0);
            const int32_t ncx1 = std::min<int32_t>(ln.cx1 + dx, dst_x1);
            const int32_t ncy1 = std::min<int32_t>(ln.cy1 + dy, dst_y1);
            if (ncx1 <= ncx0 || ncy1 <= ncy0) continue;

            ln.x0 += static_cast<float>(dx);
            ln.y0 += static_cast<float>(dy);
            ln.x1 += static_cast<float>(dx);
            ln.y1 += static_cast<float>(dy);
            ln.cx0 = ncx0; ln.cy0 = ncy0; ln.cx1 = ncx1; ln.cy1 = ncy1;
            ln.rgba = (ln.rgba & 0x00FFFFFFu) | (a1 << 24);
            ln.target_off = window_off;
            ln.commit_pass = pass_id;
            recorded_lines_[w_line++] = ln;
        }
        recorded_lines_.resize(w_line);

        // 2. Deduplicate identical uncommitted rects on src_off (keep the LAST occurrence) and bake.
        const size_t n_rects = recorded_rects_.size();
        size_t w_rect = 0u;
        for (size_t i = 0u; i < n_rects; ++i) {
            auto rc = recorded_rects_[i];
            if (rc.target_off != src_off) {
                recorded_rects_[w_rect++] = rc;
                continue;
            }
            bool shadowed = false;
            for (size_t j = i + 1u; j < n_rects; ++j) {
                const auto& o = recorded_rects_[j];
                if (o.target_off == src_off &&
                    o.x0 == rc.x0 && o.y0 == rc.y0 && o.x1 == rc.x1 && o.y1 == rc.y1) {
                    shadowed = true;
                    break;
                }
            }
            if (shadowed) continue;

            const uint32_t a0 = (rc.rgba >> 24) & 0xFFu;
            const uint32_t a1 = scale_alpha(a0);
            if (a1 == 0u) continue;
            const int32_t nx0 = std::max<int32_t>(rc.x0 + dx, dst_x0);
            const int32_t ny0 = std::max<int32_t>(rc.y0 + dy, dst_y0);
            const int32_t nx1 = std::min<int32_t>(rc.x1 + dx, dst_x1);
            const int32_t ny1 = std::min<int32_t>(rc.y1 + dy, dst_y1);
            if (nx1 <= nx0 || ny1 <= ny0) continue;

            rc.x0 = nx0; rc.y0 = ny0; rc.x1 = nx1; rc.y1 = ny1;
            rc.rgba = (rc.rgba & 0x00FFFFFFu) | (a1 << 24);
            rc.target_off = window_off;
            recorded_rects_[w_rect++] = rc;
        }
        recorded_rects_.resize(w_rect);

        // 3. Bake uncommitted texts on src_off onto window_off with offset, clip, and opacity.
        const size_t n_texts = recorded_texts_.size();
        size_t w_text = 0u;
        for (size_t i = 0u; i < n_texts; ++i) {
            auto tx = recorded_texts_[i];
            if (tx.target_off != src_off) {
                recorded_texts_[w_text++] = tx;
                continue;
            }
            const uint32_t a0 = (tx.rgba >> 24) & 0xFFu;
            const uint32_t a1 = scale_alpha(a0);
            if (a1 == 0u) continue;
            const int32_t ncx0 = std::max<int32_t>(tx.cx0 + dx, dst_x0);
            const int32_t ncy0 = std::max<int32_t>(tx.cy0 + dy, dst_y0);
            const int32_t ncx1 = std::min<int32_t>(tx.cx1 + dx, dst_x1);
            const int32_t ncy1 = std::min<int32_t>(tx.cy1 + dy, dst_y1);
            if (ncx1 <= ncx0 || ncy1 <= ncy0) continue;

            tx.x += static_cast<float>(dx);
            tx.y += static_cast<float>(dy);
            tx.cx0 = ncx0; tx.cy0 = ncy0; tx.cx1 = ncx1; tx.cy1 = ncy1;
            tx.rgba = (tx.rgba & 0x00FFFFFFu) | (a1 << 24);
            tx.target_off = window_off;
            recorded_texts_[w_text++] = tx;
        }
        recorded_texts_.resize(w_text);
    }

    const std::vector<GpuRecordedOverlayLine>& recorded_overlay_lines() const noexcept { return recorded_lines_; }
    const std::vector<GpuRecordedOverlayRect>& recorded_overlay_rects() const noexcept { return recorded_rects_; }
    const std::vector<GpuRecordedOverlayText>& recorded_overlay_texts() const noexcept { return recorded_texts_; }

    bool record_gpu_overlay_rect(
        int32_t x0, int32_t y0, int32_t x1, int32_t y1,
        uint8_t r, uint8_t g, uint8_t b, uint8_t a,
        void* target_off,
        bool  on_window_off = false
    ) noexcept {
        if (recorded_rects_.size() >= kMaxGpuLines) return false;
        if (a == 0u || x1 <= x0 || y1 <= y0) return true;
        GpuRecordedOverlayRect rc{};
        rc.x0 = x0; rc.y0 = y0; rc.x1 = x1; rc.y1 = y1;
        rc.rgba = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
                  (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
        rc.target_off = target_off;
        rc.on_window_off = on_window_off;
        try {
            recorded_rects_.push_back(rc);
        } catch (...) {
            return false;
        }
        return true;
    }

    bool record_gpu_overlay_text(
        float          x,
        float          y,
        const int32_t* clip_rc,
        const wchar_t* text,
        int32_t        text_len,
        int32_t        flags1,
        int32_t        flags2,
        int32_t        is_vert,
        void*          gp_font,
        HFONT          hfont,
        uint8_t        r,
        uint8_t        g,
        uint8_t        b,
        uint8_t        a,
        void*          target_off
    ) noexcept {
        if (recorded_texts_.size() >= kMaxGpuTexts) return false;
        if (!text || text_len <= 0 || text_len > 256) return false;
        if (a == 0u) return true;

        const uint32_t hit_idx = acquire_text_sprite(text, text_len, flags1, flags2, is_vert, gp_font, hfont);
        if (hit_idx >= kTextSpriteCacheCap) return false;

        GpuRecordedOverlayText tx{};
        tx.x = x;
        tx.y = y;
        if (clip_rc) {
            tx.cx0 = clip_rc[0]; tx.cy0 = clip_rc[1]; tx.cx1 = clip_rc[2]; tx.cy1 = clip_rc[3];
        } else {
            tx.cx0 = -100000; tx.cy0 = -100000; tx.cx1 = 100000; tx.cy1 = 100000;
        }
        tx.rgba = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
                  (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
        tx.sprite_idx = hit_idx;
        tx.sprite_gen = text_sprites_[hit_idx].gen;
        tx.target_off = target_off;
        try {
            recorded_texts_.push_back(tx);
        } catch (...) {
            return false;
        }
        return true;
    }

    // Measures text exactly as record_gpu_overlay_text / CSP's PWFont::DrawTextCore would lay it out
    // (same GDI+ font + StringFormat, GDI fallback) and returns the drawn ink box relative to the
    // anchor point. Shares the LRU sprite cache, so measuring a string that is drawn next is free.
    bool measure_overlay_text(
        const wchar_t* text, int32_t text_len,
        int32_t flags1, int32_t flags2, int32_t is_vert,
        void* gp_font, HFONT hfont,
        int32_t& out_rel_x0, int32_t& out_rel_y0, int32_t& out_rel_x1, int32_t& out_rel_y1
    ) noexcept {
        if (!text || text_len <= 0 || text_len > 256) return false;
        const uint32_t idx = acquire_text_sprite(text, text_len, flags1, flags2, is_vert, gp_font, hfont);
        if (idx >= kTextSpriteCacheCap) return false;
        const auto& sl = text_sprites_[idx];
        // Sprites carry a 2 px rasterization margin on the right / bottom edge.
        out_rel_x0 = sl.ox;
        out_rel_y0 = sl.oy;
        out_rel_x1 = sl.ox + std::max<int32_t>(1, sl.w - 2);
        out_rel_y1 = sl.oy + std::max<int32_t>(1, sl.h - 2);
        return true;
    }

    // Returns the sprite cache slot holding the rasterized text (cache hit, or rasterize + LRU insert).
    // UINT32_MAX when the text cannot be rasterized.
    uint32_t acquire_text_sprite(
        const wchar_t* text, int32_t text_len,
        int32_t flags1, int32_t flags2, int32_t is_vert,
        void* gp_font, HFONT hfont
    ) noexcept {
        if (!text || text_len <= 0 || text_len > 256) return UINT32_MAX;
        LOGFONTW lf{};
        const bool has_lf = (hfont != nullptr && GetObjectW(hfont, sizeof(LOGFONTW), &lf) == sizeof(LOGFONTW));
        const uintptr_t gp_key = has_lf ? 0u : reinterpret_cast<uintptr_t>(gp_font);

        uint64_t h = 14695981039346656037ULL;
        auto mix_bytes = [&](const void* p, size_t n) noexcept {
            const auto* bp = reinterpret_cast<const uint8_t*>(p);
            for (size_t i = 0u; i < n; ++i) { h ^= bp[i]; h *= 1099511628211ULL; }
        };
        mix_bytes(text, static_cast<size_t>(text_len) * sizeof(wchar_t));
        mix_bytes(&flags1, sizeof(flags1));
        mix_bytes(&flags2, sizeof(flags2));
        mix_bytes(&is_vert, sizeof(is_vert));
        mix_bytes(&has_lf, sizeof(has_lf));
        if (has_lf) mix_bytes(&lf, sizeof(lf));
        else        mix_bytes(&gp_key, sizeof(gp_key));

        // 1. Check LRU sprite cache (zero GDI+/GDI rasterization on repeat strings like "24.0 fps").
        uint32_t hit_idx = UINT32_MAX;
        for (uint32_t i = 0u; i < kTextSpriteCacheCap; ++i) {
            const auto& sl = text_sprites_[i];
            if (sl.gen == 0ULL || sl.key_hash != h) continue;
            if (sl.flags1 != flags1 || sl.flags2 != flags2 || sl.is_vert != is_vert) continue;
            if (sl.has_lf != has_lf) continue;
            if (has_lf) {
                if (std::memcmp(&sl.lf, &lf, sizeof(LOGFONTW)) != 0) continue;
            } else {
                if (sl.gp_font_key != gp_key) continue;
            }
            if (sl.text.size() != static_cast<size_t>(text_len) ||
                std::wmemcmp(sl.text.data(), text, static_cast<size_t>(text_len)) != 0) {
                continue;
            }
            hit_idx = i;
            break;
        }

        if (hit_idx != UINT32_MAX) {
            text_sprites_[hit_idx].last_use = ++text_sprite_lru_clock_;
            text_sprite_cache_hits_.fetch_add(1u, std::memory_order_relaxed);
        } else {
            // 2. Cache miss: rasterize immediately while caller's gp_font / hfont are live!
            std::vector<uint8_t> pixels;
            int32_t sw = 0, sh = 0, sox = 0, soy = 0;
            bool ok = false;
            if (gp_font != nullptr) {
                ok = rasterize_text_gdiplus(text, text_len, flags1, flags2, is_vert, gp_font, pixels, sw, sh, sox, soy);
            }
            if (!ok) {
                ok = rasterize_text_gdi(text, text_len, flags1, hfont, pixels, sw, sh, sox, soy);
            }
            if (!ok || sw <= 0 || sh <= 0 || pixels.size() < static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4u) {
                return UINT32_MAX;
            }

            // Pick an empty or LRU slot (avoid evicting slots already referenced in this frame if possible).
            uint32_t pick = 0u;
            uint64_t oldest = UINT64_MAX;
            for (uint32_t i = 0u; i < kTextSpriteCacheCap; ++i) {
                if (text_sprites_[i].gen == 0ULL) { pick = i; break; }
                bool in_cur_frame = false;
                for (const auto& rt : recorded_texts_) {
                    if (rt.sprite_idx == i && rt.sprite_gen == text_sprites_[i].gen) {
                        in_cur_frame = true;
                        break;
                    }
                }
                const uint64_t rank = in_cur_frame ? (text_sprites_[i].last_use | (1ULL << 62)) : text_sprites_[i].last_use;
                if (rank < oldest) { oldest = rank; pick = i; }
            }

            auto& sl = text_sprites_[pick];
            try {
                sl.text.assign(text, static_cast<size_t>(text_len));
            } catch (...) {
                return UINT32_MAX;
            }
            sl.key_hash    = h;
            sl.gen         = ++text_sprite_gen_clock_;
            sl.last_use    = ++text_sprite_lru_clock_;
            sl.w           = sw;
            sl.h           = sh;
            sl.ox          = sox;
            sl.oy          = soy;
            sl.flags1      = flags1;
            sl.flags2      = flags2;
            sl.is_vert     = is_vert;
            sl.has_lf      = has_lf;
            sl.lf          = lf;
            sl.gp_font_key = gp_key;
            sl.bgra_pixels = std::move(pixels);
            sl.gpu_dirty   = true;
            hit_idx = pick;
            text_sprite_cache_misses_.fetch_add(1u, std::memory_order_relaxed);
        }
        return hit_idx;
    }

    // True when n_rects more rects and n_texts more texts can be recorded this frame (FPS readout HUD:
    // all of it or nothing, so CSP's own text is recorded instead when the lists are full).
    bool overlay_capacity(uint32_t n_rects, uint32_t n_texts) const noexcept {
        return recorded_rects_.size() + n_rects <= kMaxGpuLines && recorded_texts_.size() + n_texts <= kMaxGpuTexts;
    }

    // 8-bit coverage of the cached GDI text sprite for (text, hfont) with flags 0 (CPU-frame FPS readout).
    // Shares the LRU sprite cache with record_gpu_overlay_text; needs no D3D device. out_ox / out_oy are the
    // sprite origin relative to the text anchor (GDI cell top-left).
    bool copy_text_sprite_coverage(const wchar_t* text, int32_t len, HFONT hfont,
                                   std::vector<uint8_t>& out_a8, int32_t& out_w, int32_t& out_h,
                                   int32_t& out_ox, int32_t& out_oy) noexcept {
        const uint32_t i = acquire_text_sprite(text, len, 0, 0, 0, nullptr, hfont);
        if (i >= kTextSpriteCacheCap) return false;
        const auto& sl = text_sprites_[i];
        const size_t n = static_cast<size_t>(sl.w) * static_cast<size_t>(sl.h);
        if (sl.w <= 0 || sl.h <= 0 || sl.bgra_pixels.size() < n * 4u) return false;
        out_w = sl.w; out_h = sl.h; out_ox = sl.ox; out_oy = sl.oy;
        try {
            out_a8.resize(n);
        } catch (...) {
            return false;
        }
        for (size_t p = 0u; p < n; ++p) out_a8[p] = sl.bgra_pixels[p * 4u + 3u];
        return true;
    }

    uint32_t recorded_overlay_text_count() const noexcept {
        return static_cast<uint32_t>(recorded_texts_.size());
    }
    uint64_t text_sprite_cache_hits() const noexcept {
        return text_sprite_cache_hits_.load(std::memory_order_relaxed);
    }
    uint64_t text_sprite_cache_misses() const noexcept {
        return text_sprite_cache_misses_.load(std::memory_order_relaxed);
    }
    uint64_t gpu_vp_texts_count() const noexcept {
        return gpu_vp_texts_total_.load(std::memory_order_relaxed);
    }

    bool record_gpu_overlay_line(
        float x0, float y0, float x1, float y1,
        const int32_t* clip_rc, int32_t thickness,
        uint8_t r, uint8_t g, uint8_t b, uint8_t a,
        void* target_off,
        bool is_int_line = false
    ) noexcept {
        if (recorded_lines_.size() >= kMaxGpuLines) return false;
        if (a == 0u) return true;
        GpuRecordedOverlayLine ln{};
        ln.x0 = x0; ln.y0 = y0; ln.x1 = x1; ln.y1 = y1;
        ln.thickness = std::clamp<int32_t>(thickness, 1, 64);
        ln.is_int_line = is_int_line;
        ln.half_w = 0.5f * static_cast<float>(ln.thickness);
        if (clip_rc) {
            ln.cx0 = clip_rc[0]; ln.cy0 = clip_rc[1]; ln.cx1 = clip_rc[2]; ln.cy1 = clip_rc[3];
        } else {
            ln.cx0 = -100000; ln.cy0 = -100000; ln.cx1 = 100000; ln.cy1 = 100000;
        }
        ln.rgba = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
                  (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
        ln.target_off = target_off;
        try {
            recorded_lines_.push_back(ln);
        } catch (...) {
            return false;
        }
        return true;
    }

    uint32_t recorded_overlay_line_count() const noexcept {
        return static_cast<uint32_t>(recorded_lines_.size());
    }

    uint64_t gpu_vp_presents_count() const noexcept { return gpu_vp_presents_.load(std::memory_order_relaxed); }
    uint64_t gpu_vp_uploads_count()  const noexcept { return gpu_vp_uploads_.load(std::memory_order_relaxed); }
    uint64_t gpu_vp_lines_count()    const noexcept { return gpu_vp_lines_total_.load(std::memory_order_relaxed); }
    uint64_t stale_vp_guards_count() const noexcept { return stale_vp_guards_.load(std::memory_order_relaxed); }
    uint64_t swapchain_creates_count()     const noexcept { return swapchain_creates_.load(std::memory_order_relaxed); }
    uint64_t swapchain_reuses_count()      const noexcept { return swapchain_reuses_.load(std::memory_order_relaxed); }
    uint64_t swapchain_stale_drops_count() const noexcept { return swapchain_stale_drops_.load(std::memory_order_relaxed); }
    uint64_t first_mount_gpu_waits_count() const noexcept { return first_mount_gpu_waits_.load(std::memory_order_relaxed); }
    uint64_t ov_drop_slot_count()          const noexcept { return ov_drop_slot_.load(std::memory_order_relaxed); }
    uint64_t ov_drop_clip_count()          const noexcept { return ov_drop_clip_.load(std::memory_order_relaxed); }
    static bool should_defer_mounted_lease_reshape(
        bool is_playback_lease, bool lease_mounted, bool geom_or_size_changed
    ) noexcept {
        return is_playback_lease && lease_mounted && geom_or_size_changed;
    }
    uint64_t diag_reshape_while_mounted() const noexcept {
        return diag_reshape_while_mounted_.load(std::memory_order_relaxed);
    }
    bool queue_mirror_sample_16(const D3D11FlipRect& /*sc*/) noexcept {
        if (!dev_ || !ctx_ || !tex_mirror_ || swap_w_ <= 0 || swap_h_ <= 0) return false;
        if (!bb_stage_) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width              = 16u;
            sd.Height             = 1u;
            sd.MipLevels          = 1u;
            sd.ArraySize          = 1u;
            sd.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count   = 1u;
            sd.Usage              = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &bb_stage_)) || !bb_stage_) {
                bb_stage_ = nullptr;
                return false;
            }
        }
        int idx = 0;
        for (int r = 0; r < 4; ++r) {
            const UINT py = static_cast<UINT>((static_cast<int64_t>(swap_h_) * (2 * r + 1)) / 8);
            const UINT cy = (py < static_cast<UINT>(swap_h_)) ? py : static_cast<UINT>(swap_h_ - 1);
            for (int c = 0; c < 4; ++c) {
                const UINT px = static_cast<UINT>((static_cast<int64_t>(swap_w_) * (2 * c + 1)) / 8);
                const UINT cx = (px < static_cast<UINT>(swap_w_)) ? px : static_cast<UINT>(swap_w_ - 1);
                D3D11_BOX box{ cx, cy, 0u, cx + 1u, cy + 1u, 1u };
                ctx_->CopySubresourceRegion(bb_stage_, 0u, static_cast<UINT>(idx++), 0u, 0u, tex_mirror_, 0u, &box);
            }
        }
        ctx_->Flush(); // nothing else may be submitted before the settle reads this back: unflushed, it never completes
        bb_last_valid_   = false;
        bb_stage_queued_ = true;
        return true;
    }

    bool read_mirror_sample_16(uint32_t out_bgra[16], bool wait_gpu = false) noexcept {
        if (!out_bgra) return false;
        if (ctx_ && bb_stage_ && bb_stage_queued_) {
            D3D11_MAPPED_SUBRESOURCE mr{};
            const UINT flags = wait_gpu ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT;
            const HRESULT hr = ctx_->Map(bb_stage_, 0u, D3D11_MAP_READ, flags, &mr);
            if (FAILED(hr) || !mr.pData) return false;
            std::memcpy(bb_last_bgra_, mr.pData, 16u * sizeof(uint32_t));
            ctx_->Unmap(bb_stage_, 0u);
            bb_stage_queued_ = false;
            bb_last_valid_   = true;
            std::memcpy(out_bgra, bb_last_bgra_, 16u * sizeof(uint32_t));
            return true;
        }
        if (!bb_stage_queued_ && bb_last_valid_) {
            std::memcpy(out_bgra, bb_last_bgra_, 16u * sizeof(uint32_t));
            return true;
        }
        return false;
    }

    // UI thread, inside WM_PAINT: a busy or hung driver must not hold the canvas for the sake of a comparison sample.
    // Queued and flushed one CPU paint ago, so it is normally there at once; without it an old picture is not recognised,
    // hence not too short a wait either.
    bool read_mirror_sample_16_bounded(uint32_t out_bgra[16], uint32_t max_us = 20000u) noexcept {
        LARGE_INTEGER f{}, t0{}, t1{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        for (;;) {
            if (read_mirror_sample_16(out_bgra, false)) return true;
            if (!bb_stage_queued_) return false;
            QueryPerformanceCounter(&t1);
            if (f.QuadPart <= 0 || (t1.QuadPart - t0.QuadPart) * 1000000LL / f.QuadPart >= static_cast<int64_t>(max_us)) return false;
            ::SwitchToThread();
        }
    }
    void debug_seed_mirror_sample_for_test(const uint32_t bgra[16]) noexcept {
        if (!bgra) return;
        std::memcpy(bb_last_bgra_, bgra, 16u * sizeof(uint32_t));
        bb_stage_queued_ = false;
        bb_last_valid_   = true;
    }

    bool take_s0_sample_16(uint32_t out_bgra[16]) noexcept {
        if (!out_bgra || !s0_sample_valid_) return false;
        std::memcpy(out_bgra, s0_sample_bgra_, 16u * sizeof(uint32_t));
        s0_sample_valid_ = false;
        return true;
    }

    bool     has_warm_playback_swapchain() const noexcept { return warm_pl_sc_ != nullptr; }
    void     mark_warm_playback_swapchain_stale() noexcept { if (warm_pl_sc_) warm_pl_stale_ = true; }

    enum class AttachOwner : uint8_t {
        None          = 0,
        ViewportFlip  = 1,
        PlaybackLease = 2
    };

    struct GpuDeviceRef {
        ID3D11Device*        dev                  = nullptr;
        ID3D11DeviceContext* ctx                  = nullptr;
        uint64_t             device_gen           = 0ULL;
        uint64_t             dedicated_vram_bytes = 0ULL;
    };

    AttachOwner attach_owner() const noexcept {
        return attach_owner_.load(std::memory_order_acquire);
    }

    D3D11FlipRect scope_rect() const noexcept {
        return scope_rc_;
    }

    GpuDeviceRef device_ref() const noexcept {
        return GpuDeviceRef{ dev_, ctx_, device_gen_.load(std::memory_order_acquire), dedicated_vram_bytes_ };
    }

    // Creates ONLY the D3D11 hardware device, context, and viewport shaders (NO DComp, NO swapchain, NO HWND).
    // Safe to call at idle or on first playback frame with 0.000 ms brush latency impact!
    // The user picked GPU again after an automatic or manual switch to the CPU (UI thread).
    void allow_device_retry() noexcept {
        permanently_disabled_.store(false, std::memory_order_relaxed);
        create_retry_at_ms_ = 0ULL;
        attach_retry_at_ms_ = 0ULL;
        composition_host().allow_retry();
    }

    bool ensure_device() noexcept {
        if (permanently_disabled_.load(std::memory_order_relaxed)) return false;
        // A failed creation costs tens of milliseconds and this runs from WM_PAINT: never retry it frame by frame.
        const uint64_t create_now_ms = GetTickCount64();
        if (create_retry_at_ms_ != 0ULL && create_now_ms < create_retry_at_ms_) return false;
        if (dev_ && ctx_) {
            const HRESULT rhr = dev_->GetDeviceRemovedReason();
            if (FAILED(rhr)) {
                handle_device_lost_hr(rhr);
            } else if (init_gpu_vp_shaders()) {
                return true;
            } else {
                create_retry_at_ms_ = GetTickCount64() + kDeviceCreateRetryMs;
                last_fail_step_.store(16u, std::memory_order_relaxed);
                GpuHealth::get().note(GpuFault::DeviceCreate, create_now_ms);
                return false;
            }
        }
        if (!h_d3d11_) h_d3d11_ = LoadLibraryW(L"d3d11.dll");
        if (!h_d3d11_) {
            last_fail_step_.store(1u, std::memory_order_relaxed);
            permanently_disabled_.store(true, std::memory_order_relaxed);
            return false;
        }
        auto fn_create_dev = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h_d3d11_, "D3D11CreateDevice"));
        if (!fn_create_dev) {
            last_fail_step_.store(2u, std::memory_order_relaxed);
            permanently_disabled_.store(true, std::memory_order_relaxed);
            return false;
        }
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL out_fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = fn_create_dev(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2u, D3D11_SDK_VERSION,
            &dev_, &out_fl, &ctx_
        );
        if (FAILED(hr) || !dev_ || !ctx_) {
            last_fail_step_.store(3u, std::memory_order_relaxed);
            last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
            if (ctx_) { ctx_->Release(); ctx_ = nullptr; }
            if (dev_) { dev_->Release(); dev_ = nullptr; }
            create_retry_at_ms_ = create_now_ms + kDeviceCreateRetryMs;
            GpuHealth::get().note(GpuFault::DeviceCreate, create_now_ms);
            return false;
        }
        create_retry_at_ms_ = 0ULL;
        bool software = false;
        dedicated_vram_bytes_ = 0ULL;
        IDXGIDevice* dxgi_dev = nullptr;
        if (SUCCEEDED(dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) && dxgi_dev) {
            IDXGIDevice1* dxgi_dev1 = nullptr;
            if (SUCCEEDED(dxgi_dev->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgi_dev1))) && dxgi_dev1) {
                dxgi_dev1->SetMaximumFrameLatency(2u);
                dxgi_dev1->Release();
            }
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
                DXGI_ADAPTER_DESC ad{};
                if (SUCCEEDED(adapter->GetDesc(&ad))) {
                    dedicated_vram_bytes_ = static_cast<uint64_t>(ad.DedicatedVideoMemory);
                    software = vram_exempt::is_software_adapter(ad.VendorId, ad.DeviceId, 0u);
                }
                IDXGIAdapter1* adapter1 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter1))) && adapter1) {
                    DXGI_ADAPTER_DESC1 ad1{};
                    if (SUCCEEDED(adapter1->GetDesc1(&ad1))) software = vram_exempt::is_software_adapter(ad1.VendorId, ad1.DeviceId, ad1.Flags);
                    adapter1->Release();
                }
                adapter->Release();
            }
            dxgi_dev->Release();
        }
        if (software) {
            // Answers as a "hardware" device where Windows has no graphics driver (some remote sessions and VMs). Drawing
            // on it is slower than the CPU engines and eats their cores.
            last_fail_step_.store(15u, std::memory_order_relaxed);
            if (ctx_) { ctx_->Release(); ctx_ = nullptr; }
            if (dev_) { dev_->Release(); dev_ = nullptr; }
            dedicated_vram_bytes_ = 0ULL;
            permanently_disabled_.store(true, std::memory_order_relaxed);
            GpuHealth::get().note(GpuFault::SoftwareAdapter, create_now_ms);
            return false;
        }
        device_gen_.fetch_add(1ULL, std::memory_order_acq_rel);
        if (!init_gpu_vp_shaders()) {
            // Without them nothing can be shown, and an engine that renders frames nobody shows freezes the canvas.
            last_fail_step_.store(16u, std::memory_order_relaxed);
            create_retry_at_ms_ = create_now_ms + kDeviceCreateRetryMs;
            GpuHealth::get().note(GpuFault::DeviceCreate, create_now_ms);
            return false;
        }
        return true;
    }

    // Can a new overlay go up right now? False while a failed device or swapchain waits for its next try, or while
    // DirectComposition backs off. Asked before a frame is rendered: the CPU was told to skip that paint.
    bool can_attach_now() const noexcept {
        if (permanently_disabled_.load(std::memory_order_relaxed)) return false;
        const uint64_t now = GetTickCount64();
        if (create_retry_at_ms_ != 0ULL && now < create_retry_at_ms_) return false;
        if (attach_retry_at_ms_ != 0ULL && now < attach_retry_at_ms_) return false;
        return !composition_host().permanently_disabled() && !composition_host().in_backoff();
    }

    void release_warm_playback_swapchain() noexcept {
        if (warm_pl_mirror_surf_) { warm_pl_mirror_surf_->Release(); warm_pl_mirror_surf_ = nullptr; }
        if (warm_pl_mirror_rtv_)  { warm_pl_mirror_rtv_->Release();  warm_pl_mirror_rtv_  = nullptr; }
        if (warm_pl_mirror_)      { warm_pl_mirror_->Release();      warm_pl_mirror_      = nullptr; }
        if (warm_pl_sc_)          { warm_pl_sc_->Release();          warm_pl_sc_          = nullptr; }
        warm_pl_hwnd_        = nullptr;
        warm_pl_w_           = 0;
        warm_pl_h_           = 0;
        warm_pl_has_state_   = false;
        warm_pl_stale_       = false;
        warm_pl_content_gen_ = 0ULL;
        warm_pl_tile_seq_    = 0ULL;
        warm_pl_proof_key_   = 0ULL;
        warm_pl_blank_white_ = false;
        warm_pl_all_surround_ = false;
        warm_pl_ov_hash_     = 0ULL;
        if (ctx_) {
            ctx_->ClearState();
            ctx_->Flush();
        }
    }

    // Parks an active PlaybackLease cleanly at settle completion: unmounts ONLY the Canvas visual
    // from CompositionHost's persistent HWND target (never tearing down IDCompositionTarget or
    // IDXGISwapChain1), keeping both warm across pan/zoom/scrub cycles so rapid gestures avoid
    // 80x/min DComp/MPO mode-switching and swapchain recreation.
    void park_playback_lease() noexcept {
        if (attach_owner_.load(std::memory_order_acquire) != AttachOwner::PlaybackLease) return;
        HWND old_h = active_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        attach_owner_.store(AttachOwner::None, std::memory_order_release);
        scope_rc_ = D3D11FlipRect{};
        pending_lease_reshape_ = false;
        s0_sample_valid_ = false;
        bb_stage_queued_ = false;
        bb_last_valid_   = false;
        last_pl_key_valid_ = false;
        const bool     had_state    = last_pl_state_valid_;
        const uint64_t parked_cg    = last_pl_content_gen_;
        const uint64_t parked_ts    = last_pl_tile_seq_;
        const uint64_t parked_pk    = last_pl_proof_key_;
        const bool     parked_bw    = last_pl_blank_white_;
        const bool     parked_as    = last_pl_all_surround_;
        const uint64_t parked_ov    = last_pl_ov_hash_;
        last_pl_state_valid_ = false;
        canvas_lease_.release();

        if (warm_pl_sc_ || warm_pl_mirror_) release_warm_playback_swapchain();
        if (swap_chain_ && old_h && IsWindow(old_h)) {
            warm_pl_sc_           = swap_chain_;      swap_chain_      = nullptr;
            warm_pl_mirror_       = tex_mirror_;      tex_mirror_      = nullptr;
            warm_pl_mirror_rtv_   = tex_mirror_rtv_;  tex_mirror_rtv_  = nullptr;
            warm_pl_mirror_surf_  = tex_mirror_surf_; tex_mirror_surf_ = nullptr;
            warm_pl_hwnd_         = old_h;
            warm_pl_w_            = swap_w_;
            warm_pl_h_            = swap_h_;
            warm_pl_has_state_    = had_state;
            warm_pl_stale_        = false;
            warm_pl_content_gen_  = parked_cg;
            warm_pl_tile_seq_     = parked_ts;
            warm_pl_proof_key_    = parked_pk;
            warm_pl_blank_white_  = parked_bw;
            warm_pl_all_surround_ = parked_as;
            warm_pl_ov_hash_      = parked_ov;
        } else {
            if (swap_chain_) { swap_chain_->Release(); swap_chain_ = nullptr; }
        }
        release_size_resources();
        if (ctx_) {
            ctx_->ClearState();
            ctx_->Flush();
        }
        swap_w_ = 0;
        swap_h_ = 0;
        stage_slot_ = 0;
        full_sync_needed_ = true;
        prev_hud_active_ = false;
        canvas_stage_buf_.clear(); canvas_stage_buf_.shrink_to_fit();
        tile_stage_buf_.clear();   tile_stage_buf_.shrink_to_fit();
        strip_stage_buf_.clear();  strip_stage_buf_.shrink_to_fit();
    }

    void on_hwnd_destroy(HWND hwnd) noexcept {
        if (hwnd && warm_pl_hwnd_ == hwnd) {
            release_warm_playback_swapchain();
        }
    }

    // Detaches ONLY the DComp visual/target, swapchain, and size-dependent mirror/staging textures.
    // Preserves dev_/ctx_/shaders so Engine 82's VRAM tile pool stays warm across Play/Stop cycles!
    void detach(AttachOwner owner, bool repaint_hwnd = false) noexcept {
        if (owner == AttachOwner::None || owner == AttachOwner::PlaybackLease) {
            release_warm_playback_swapchain();
        }
        const AttachOwner cur = attach_owner_.load(std::memory_order_acquire);
        const bool has_partial = (canvas_lease_.valid() || swap_chain_ != nullptr || tex_mirror_ != nullptr);
        if (cur == AttachOwner::None && !(owner == AttachOwner::None && has_partial)) return;
        if (owner != AttachOwner::None && cur != owner) return;
        HWND old_h = active_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        const D3D11FlipRect old_scope = scope_rc_;
        attach_owner_.store(AttachOwner::None, std::memory_order_release);
        scope_rc_ = D3D11FlipRect{};
        pending_lease_reshape_ = false;
        s0_sample_valid_ = false;
        bb_stage_queued_ = false;
        bb_last_valid_   = false;
        last_pl_key_valid_ = false;
        last_pl_state_valid_ = false;
        // Engine 83 PR 1 (P0-3): unmount ONLY CompositionLayer::Canvas. The shared IDCompositionDevice, every
        // other layer and the shared ID3D11Device stay untouched (the lease is a no-op when already stale).
        canvas_lease_.release();
        if (cur == AttachOwner::ViewportFlip) composition_host().unregister_device_user(CompositionDeviceUser::Engine72);
        release_size_resources();
        if (swap_chain_) {
            swap_chain_->Release();
            swap_chain_ = nullptr;
        }
        if (ctx_) {
            ctx_->ClearState();
            ctx_->Flush();
        }
        swap_w_ = 0;
        swap_h_ = 0;
        stage_slot_ = 0;
        full_sync_needed_ = true;
        prev_hud_active_ = false;
        // Return grow-only host staging RAM (up to 64-256 MB on 4K-8K canvases) back to OS on detach!
        canvas_stage_buf_.clear(); canvas_stage_buf_.shrink_to_fit();
        tile_stage_buf_.clear();   tile_stage_buf_.shrink_to_fit();
        strip_stage_buf_.clear();  strip_stage_buf_.shrink_to_fit();
        if (repaint_hwnd && old_h && IsWindow(old_h)) {
            RECT r{};
            const RECT* rp = nullptr;
            if (!old_scope.empty()) {
                r = RECT{ old_scope.x0, old_scope.y0, old_scope.x1, old_scope.y1 };
                rp = &r;
            }
            if (window_invalidate_fn_) {
                window_invalidate_fn_(old_h, rp);
            } else {
                InvalidateRect(old_h, rp, FALSE);
            }
        }
    }

    // Canvas-scoped DComp presentation for Engine 82 (GPU Playback Renderer) when full-window
    // Engine 72 (`exp_viewport_d3d11_flip`) is OFF! Mounts a DComp visual strictly over `scope_rc`
    // so Timeline, palettes, rulers, and docked panels continue painting natively through GDI.
    static uint64_t hash_playback_overlays(
        const GpuViewportFrameParams& p,
        const std::vector<GpuRecordedOverlayLine>& lines,
        const std::vector<GpuRecordedOverlayRect>& rects,
        const std::vector<GpuRecordedOverlayText>& texts
    ) noexcept {
        uint64_t h = 14695981039346656037ULL;
        auto mix  = [&h](uint64_t v) noexcept { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFFu; h *= 1099511628211ULL; } };
        auto mixf = [&mix](float f) noexcept { uint32_t b = 0; std::memcpy(&b, &f, sizeof(b)); mix(b); };
        auto mixp = [&mix](const void* q) noexcept { mix(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(q))); };
        auto mixi = [&mix](int64_t v) noexcept { mix(static_cast<uint64_t>(v)); };
        const uint32_t n_slots = (p.overlay_slot_count < GpuViewportFrameParams::kMaxOverlayOffs)
            ? p.overlay_slot_count : GpuViewportFrameParams::kMaxOverlayOffs;
        mixi(n_slots);
        for (uint32_t i = 0; i < n_slots; ++i) {
            const auto& s = p.overlay_slots[i];
            mixp(s.off); mixi(s.dx); mixi(s.dy); mixi(s.opacity); mixi(s.composited ? 1 : 0);
        }
        mixi(static_cast<int64_t>(lines.size()));
        for (const GpuRecordedOverlayLine& l : lines) {
            mixf(l.x0); mixf(l.y0); mixf(l.x1); mixf(l.y1); mixf(l.half_w);
            mixi(l.cx0); mixi(l.cy0); mixi(l.cx1); mixi(l.cy1); mix(l.rgba); mixp(l.target_off);
        }
        mixi(static_cast<int64_t>(rects.size()));
        for (const GpuRecordedOverlayRect& r : rects) {
            mixi(r.x0); mixi(r.y0); mixi(r.x1); mixi(r.y1); mix(r.rgba); mixp(r.target_off); mixi(r.on_window_off ? 1 : 0);
        }
        mixi(static_cast<int64_t>(texts.size()));
        for (const GpuRecordedOverlayText& t : texts) {
            mixf(t.x); mixf(t.y); mixi(t.cx0); mixi(t.cy0); mixi(t.cx1); mixi(t.cy1);
            mix(t.rgba); mix(t.sprite_idx); mix(t.sprite_gen); mixp(t.target_off);
        }
        return h;
    }

    static bool can_reuse_warm_playback_swapchain(
        bool     warm_stale,
        bool     has_parked_state,
        uint64_t parked_content_gen, uint64_t cur_content_gen,
        uint64_t parked_tile_seq,    uint64_t cur_tile_seq,
        uint64_t parked_proof_key,   uint64_t cur_proof_key,
        bool     parked_blank_white, bool     cur_blank_white,
        bool     parked_all_surround,bool     cur_all_surround,
        uint64_t parked_ov_hash,     uint64_t cur_ov_hash
    ) noexcept {
        if (warm_stale) return false;
        if (!has_parked_state) return true;
        return parked_content_gen == cur_content_gen &&
               parked_tile_seq == cur_tile_seq &&
               parked_proof_key == cur_proof_key &&
               parked_blank_white == cur_blank_white &&
               parked_all_surround == cur_all_surround &&
               parked_ov_hash == cur_ov_hash;
    }

    // Identity of one PlaybackLease frame: the canvas pixels (render_seq + SRV + its window), the full ViewMap /
    // surround / proofing inputs, the scope, and every recorded overlay primitive (field-wise, never padding bytes).
    // Equal keys => render_gpu_viewport_to_mirror would produce the same mirror pixels.
    static uint64_t playback_lease_frame_key(
        HWND hwnd, const D3D11FlipRect& scope_rc, const GpuViewportFrameParams& p, const void* swap_chain,
        const std::vector<GpuRecordedOverlayLine>& lines, const std::vector<GpuRecordedOverlayRect>& rects,
        const std::vector<GpuRecordedOverlayText>& texts) noexcept {
        uint64_t h = 14695981039346656037ULL;
        auto mix = [&h](uint64_t v) noexcept { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFFu; h *= 1099511628211ULL; } };
        auto mixd = [&mix](double d) noexcept { uint64_t b = 0; std::memcpy(&b, &d, sizeof(b)); mix(b); };
        auto mixp = [&mix](const void* q) noexcept { mix(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(q))); };
        auto mixi = [&mix](int64_t v) noexcept { mix(static_cast<uint64_t>(v)); };
        mixp(hwnd); mixp(swap_chain);
        mixi(scope_rc.x0); mixi(scope_rc.y0); mixi(scope_rc.x1); mixi(scope_rc.y1);
        mix(p.render_seq); mix(p.content_gen); mix(p.tile_seq); mixp(p.external_canvas_srv);
        mixi(p.ext_w); mixi(p.ext_h); mixi(p.ext_org_x); mixi(p.ext_org_y);
        mixi(p.all_surround ? 1 : 0); mixi(p.blank_white ? 1 : 0);
        mixi(p.clip_x0); mixi(p.clip_y0); mixi(p.clip_x1); mixi(p.clip_y1);
        mixi(p.origin_x); mixi(p.origin_y);
        for (double m : p.matrix6) mixd(m);
        mixd(p.mip_scale); mixd(p.zoom_scale); mixd(p.dpi_scale); mixd(p.view_bias_x); mixd(p.view_bias_y);
        mixi(p.half_px_center); mixi(p.checker_sz); mixi(p.lvl0_w); mixi(p.lvl0_h);
        for (int i = 0; i < 3; ++i) { mixi(p.surround_rgb[i]); mixi(p.checker_a_rgb[i]); mixi(p.checker_b_rgb[i]); }
        mixp(p.proof_lut_srv); mixi(p.proof_lut_n); mix(p.proof_key);
        mix(hash_playback_overlays(p, lines, rects, texts));
        return h;
    }
    // Pure gate: the frame already on the swapchain is identical (same render_seq, same key) and redundant presents
    // are being suppressed (external limiter loaded). render_seq == 0 is "unknown": always present.
    static bool can_skip_identical_lease_present(bool skip_enabled, uint64_t render_seq, bool last_valid,
                                                 uint64_t last_key, uint64_t key, bool lease_mounted) noexcept {
        return skip_enabled && render_seq != 0ULL && last_valid && lease_mounted && key == last_key;
    }
    uint64_t identical_present_skips() const noexcept { return identical_present_skips_.load(std::memory_order_relaxed); }

    bool try_present_playback_lease(
        HWND                          hwnd,
        const D3D11FlipRect&          scope_rc,
        const GpuViewportFrameParams& p,
        D3D11FlipTimings*             timings = nullptr,
        bool                          skip_identical = false
    ) noexcept {
        lease_fail_hard_ = false;
        const uint64_t losses = device_losts_.load(std::memory_order_relaxed);
        if (present_playback_lease_impl(hwnd, scope_rc, p, timings, skip_identical)) {
            lease_fail_hard_ = false;
            return true;
        }
        // Device losses are counted where they are detected; a DirectComposition back-off is someone else's window.
        if (lease_fail_hard_ && losses == device_losts_.load(std::memory_order_relaxed) && !composition_host().in_backoff()) {
            GpuHealth::get().note(GpuFault::PresentFailed, GetTickCount64());
        }
        return false;
    }

    void debug_hold_attach_for_test(uint64_t until_ms) noexcept { attach_retry_at_ms_ = until_ms; }
    // The last try_present_playback_lease() failed on the GPU's side (not a window that was just resized or hidden).
    bool last_lease_failure_was_gpu() const noexcept { return lease_fail_hard_; }

private:
    bool present_playback_lease_impl(
        HWND                          hwnd,
        const D3D11FlipRect&          scope_rc,
        const GpuViewportFrameParams& p,
        D3D11FlipTimings*             timings,
        bool                          skip_identical
    ) noexcept {
        if (permanently_disabled_.load(std::memory_order_relaxed)) return false;
        if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || scope_rc.empty()) return false;
        if (!p.active || (!p.all_surround && !p.blank_white && !p.external_canvas_srv)) return false;
        RECT cli_rc{};
        if (!GetClientRect(hwnd, &cli_rc) || cli_rc.right <= 0 || cli_rc.bottom <= 0 ||
            scope_rc.x0 < 0 || scope_rc.y0 < 0 ||
            scope_rc.x1 > cli_rc.right || scope_rc.y1 > cli_rc.bottom) {
            detach(AttachOwner::PlaybackLease, true);
            return false;
        }
        // Never hijack an active full-window ViewportFlip attachment (full-window try_present handles it!)
        if (attach_owner_.load(std::memory_order_acquire) == AttachOwner::ViewportFlip) return false;
        lease_fail_hard_ = true;

        static const int64_t s_freq = []() noexcept {
            LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        LARGE_INTEGER t0{};
        if (timings) QueryPerformanceCounter(&t0);

        const uint64_t cur_ov_hash = hash_playback_overlays(p, recorded_lines_, recorded_rects_, recorded_texts_);
        if (warm_pl_sc_ != nullptr &&
            !can_reuse_warm_playback_swapchain(
                warm_pl_stale_, warm_pl_has_state_,
                warm_pl_content_gen_, p.content_gen,
                warm_pl_tile_seq_,    p.tile_seq,
                warm_pl_proof_key_,   p.proof_key,
                warm_pl_blank_white_, p.blank_white,
                warm_pl_all_surround_, p.all_surround,
                warm_pl_ov_hash_,     cur_ov_hash)) {
            release_warm_playback_swapchain();
            swapchain_stale_drops_.fetch_add(1, std::memory_order_relaxed);
        }

        if (!attach_scoped(hwnd, scope_rc, AttachOwner::PlaybackLease)) {
            detach(AttachOwner::PlaybackLease, true);
            return false;
        }
        if (!has_gpu_vp_ready()) {
            detach(AttachOwner::PlaybackLease, true);
            return false;
        }

        LARGE_INTEGER t_prep{};
        if (timings) QueryPerformanceCounter(&t_prep);

        // External Present1 limiter: a duplicate WM_PAINT of the frame the swapchain already shows (Engine 82
        // Same-Frame Reuse with the same transform and overlays) needs no Present1 at all; presenting it again only
        // burns a ~16.7 ms limiter slot on the UI thread. The DComp visual keeps showing the identical pixels.
        const uint64_t pl_key = playback_lease_frame_key(hwnd, scope_rc, p, swap_chain_, recorded_lines_, recorded_rects_,
                                                         recorded_texts_);
        if (!pending_lease_reshape_ &&
            can_skip_identical_lease_present(skip_identical, p.render_seq, last_pl_key_valid_, last_pl_key_, pl_key,
                                             canvas_lease_.mounted())) {
            begin_gpu_vp_overlay_capture();
            identical_present_skips_.fetch_add(1, std::memory_order_relaxed);
            if (timings) {
                timings->prep_us     = (t_prep.QuadPart > t0.QuadPart) ? static_cast<uint64_t>(((t_prep.QuadPart - t0.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                timings->copy_us     = 0ULL;
                timings->present_us  = 0ULL;
                timings->area_px     = scope_rc.area();
                timings->used_gpu_vp = true;
            }
            return true;
        }

        const D3D11FlipRect inner{ scope_rc.x0, scope_rc.y0, scope_rc.x1, scope_rc.y1 };
        const uint32_t lines_drawn = render_gpu_viewport_to_mirror(p, p.external_canvas_srv, inner);
        // Clear captured overlays immediately after rendering so lines/rects can never accumulate across frames.
        begin_gpu_vp_overlay_capture();
        if (!vp_render_ok_ || !ctx_ || !swap_chain_ || !tex_mirror_) {
            detach(AttachOwner::PlaybackLease, true);
            return false;
        }

        LARGE_INTEGER t_draw{};
        if (timings) QueryPerformanceCounter(&t_draw);

        ID3D11Texture2D* back_buf = nullptr;
        HRESULT hr_buf = swap_chain_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf));
        if (FAILED(hr_buf) || !back_buf) {
            if (!handle_device_lost_hr(hr_buf)) {
                detach(AttachOwner::PlaybackLease, true);
            }
            return false;
        }
        ctx_->CopyResource(back_buf, tex_mirror_);
        back_buf->Release();

        const bool first_mount = !canvas_lease_.mounted();
        const bool need_sync_reshape = pending_lease_reshape_;
        if (first_mount) {
            queue_mirror_sample_16(scope_rc);
        }
        if (first_mount || need_sync_reshape) {
            wait_first_mount_gpu_ready();
        }
        if (first_mount) {
            s0_sample_valid_ = read_mirror_sample_16(s0_sample_bgra_, false);
        }
        DXGI_PRESENT_PARAMETERS pp{};
        HRESULT hr_pres = swap_chain_->Present1(0u, 0u, &pp);
        if (SUCCEEDED(hr_pres) && (first_mount || need_sync_reshape) && ctx_) {
            // Ensure Present1 reaches WDDM before CompositionHost::mount_slot() AddVisual+Commit exposes it to DWM.
            ctx_->Flush();
        }
        if (!on_canvas_presented(hr_pres)) {
            detach(AttachOwner::PlaybackLease, true);
            return false;
        }
        if (pending_lease_reshape_) {
            const HRESULT hr_rs = canvas_lease_.reshape(pending_lease_place_, &pending_lease_place_, 1u);
            pending_lease_reshape_ = false;
            if (FAILED(hr_rs)) {
                // The new picture would sit at the old position. Take it down; CSP repaints the canvas.
                if (!handle_device_lost_hr(hr_rs)) detach(AttachOwner::PlaybackLease, true);
                return false;
            }
        }
        last_pl_key_          = pl_key;   // on_canvas_presented cleared it; this frame is now what the swapchain shows
        last_pl_key_valid_    = true;
        last_pl_content_gen_  = p.content_gen;
        last_pl_tile_seq_     = p.tile_seq;
        last_pl_proof_key_    = p.proof_key;
        last_pl_blank_white_  = p.blank_white;
        last_pl_all_surround_ = p.all_surround;
        last_pl_ov_hash_      = cur_ov_hash;
        last_pl_state_valid_  = true;
        DXGI_FRAME_STATISTICS fs{};
        HRESULT hr_fs = swap_chain_->GetFrameStatistics(&fs);
        uint64_t sync_qpc = (SUCCEEDED(hr_fs) && fs.SyncQPCTime.QuadPart > 0)
            ? static_cast<uint64_t>(fs.SyncQPCTime.QuadPart)
            : 0ULL;
        if (sync_qpc == 0ULL) {
            DCOMPOSITION_FRAME_STATISTICS dfs{};
            if (SUCCEEDED(composition_host().frame_statistics(&dfs)) && dfs.currentTime.QuadPart > 0) {
                sync_qpc = static_cast<uint64_t>(dfs.currentTime.QuadPart);
            }
        }

        presents_.fetch_add(1, std::memory_order_relaxed);
        gpu_vp_presents_.fetch_add(1, std::memory_order_relaxed);
        gpu_vp_lines_total_.fetch_add(lines_drawn, std::memory_order_relaxed);

        if (timings) {
            LARGE_INTEGER t_done{};
            QueryPerformanceCounter(&t_done);
            timings->prep_us     = (t_prep.QuadPart > t0.QuadPart) ? static_cast<uint64_t>(((t_prep.QuadPart - t0.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->copy_us     = (t_draw.QuadPart > t_prep.QuadPart) ? static_cast<uint64_t>(((t_draw.QuadPart - t_prep.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->present_us  = (t_done.QuadPart > t_draw.QuadPart) ? static_cast<uint64_t>(((t_done.QuadPart - t_draw.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->area_px     = scope_rc.area();
            timings->full_sync   = false;
            timings->used_gdi    = false;
            timings->used_gpu_vp = true;
            timings->gpu_vp_lines = lines_drawn;
            timings->dxgi_hr     = static_cast<uint32_t>(hr_fs);
            if (SUCCEEDED(hr_fs)) {
                timings->dxgi_p_cnt = fs.PresentCount;
                timings->dxgi_p_ref = fs.PresentRefreshCount;
                timings->dxgi_s_ref = fs.SyncRefreshCount;
            }
            timings->dxgi_sqpc = sync_qpc;
        }
        return true;
    }

public:
    HWND active_hwnd() const noexcept {
        return active_hwnd_.load(std::memory_order_acquire);
    }

    bool is_attached_to(HWND hwnd) const noexcept {
        return hwnd != nullptr && hwnd == active_hwnd_.load(std::memory_order_acquire);
    }

    // Flushes D3D11 deferred destructions and trims WDDM driver backing commit so released
    // VRAM resources immediately drop out of GetProcessMemoryInfo().PrivateUsage!
    void trim_device_memory() noexcept {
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
    }

    bool has_live_device() const noexcept {
        return dev_ != nullptr;
    }

    // Must be called on the UI thread (or during detach after hooks are drained).
    void shutdown(bool repaint_hwnd = false) noexcept {
        detach(AttachOwner::None, repaint_hwnd);
        if (bb_stage_) { bb_stage_->Release(); bb_stage_ = nullptr; bb_stage_queued_ = false; }
        bb_last_valid_ = false;
        // Engine 83 PR 1 (P0-3): drop the host's idle DComp device bound to dev_ (keeps it when another layer lives).
        composition_host().release_device_if_idle();
        release_gpu_vp_resources();
        trim_device_memory();
        if (ctx_) {
            ctx_->Release();
            ctx_ = nullptr;
        }
        if (dev_) {
            dev_->Release();
            dev_ = nullptr;
        }
        dedicated_vram_bytes_ = 0ULL;
        device_gen_.fetch_add(1ULL, std::memory_order_acq_rel);
    }

    void release_idle_canvas_slots() noexcept {
        release_warm_playback_swapchain();
        if (attach_owner_.load(std::memory_order_acquire) != AttachOwner::None) return;
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            if (canvas_slots_[i].srv) { canvas_slots_[i].srv->Release(); canvas_slots_[i].srv = nullptr; }
            if (canvas_slots_[i].tex) { canvas_slots_[i].tex->Release(); canvas_slots_[i].tex = nullptr; }
            canvas_slots_[i] = GpuCanvasTexSlot{};
        }
        canvas_stage_buf_.clear(); canvas_stage_buf_.shrink_to_fit();
        tile_stage_buf_.clear();   tile_stage_buf_.shrink_to_fit();
        strip_stage_buf_.clear();  strip_stage_buf_.shrink_to_fit();
    }

    using WindowInvalidateFn = void (*)(HWND, const RECT*) noexcept;
    void set_window_invalidate_fn(WindowInvalidateFn fn) noexcept { window_invalidate_fn_ = fn; }

    static bool is_non_primary_monitor_hwnd(HWND hwnd) noexcept {
        return csp_turbo::is_non_primary_monitor_hwnd(hwnd);
    }
    static uint64_t target_monitor_period_ms(HWND hwnd) noexcept {
        return csp_turbo::target_monitor_period_ms(hwnd);
    }
    static bool query_dwm_composition_frame(uint64_t& out_cframe) noexcept {
        return csp_turbo::query_dwm_composition_frame(out_cframe);
    }

    bool wait_target_monitor_vblank(HWND hwnd) noexcept {
        if (!hwnd || !IsWindow(hwnd) || !dev_ || !is_non_primary_monitor_hwnd(hwnd)) return false;
        HMONITOR target_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (!target_mon) return false;
        IDXGIDevice* dxgi_dev = nullptr;
        if (FAILED(dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) || !dxgi_dev) {
            return false;
        }
        IDXGIAdapter* adapter = nullptr;
        const HRESULT hr_adp = dxgi_dev->GetAdapter(&adapter);
        dxgi_dev->Release();
        if (FAILED(hr_adp) || !adapter) return false;
        bool waited = false;
        for (UINT i = 0u; i < 16u; ++i) {
            IDXGIOutput* out = nullptr;
            if (adapter->EnumOutputs(i, &out) == DXGI_ERROR_NOT_FOUND || !out) break;
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(out->GetDesc(&desc)) && desc.Monitor == target_mon) {
                waited = SUCCEEDED(out->WaitForVBlank());
                out->Release();
                break;
            }
            out->Release();
        }
        adapter->Release();
        return waited;
    }

    // ---- Engine 83 PR 1: shared CompositionHost binding (Canvas layer) ----
    // Binds the process-wide host. Any Canvas lease held on the previous host is released first.
    void set_composition_host(CompositionHost* h) noexcept {
        if (h == host_) return;
        if (canvas_lease_.valid() || attach_owner_.load(std::memory_order_acquire) != AttachOwner::None) {
            detach(AttachOwner::None, false);
        }
        host_ = h;
    }
    CompositionHost&       composition_host() noexcept       { return host_ ? *host_ : own_host_; }
    const CompositionHost& composition_host() const noexcept { return host_ ? *host_ : own_host_; }
    uint64_t device_losts_count() const noexcept { return device_losts_.load(std::memory_order_relaxed); }
    bool     is_permanently_disabled() const noexcept { return permanently_disabled_.load(std::memory_order_relaxed); }

    // P1-11: DXGI_ERROR_DEVICE_REMOVED / RESET (or a removed device behind any other failure) unmounts every
    // CompositionHost layer, bumps the host device_gen, and drops this presenter's dead dev_/ctx_ (its own
    // device_gen_ bump makes Engine 82 rebuild lazily). Returns true when the failure was a device loss.
    bool handle_device_lost_hr(HRESULT hr) noexcept {
        bool lost = is_device_lost_hr(hr);
        if (!lost && dev_ && FAILED(dev_->GetDeviceRemovedReason())) lost = true;
        if (!lost) return false;
        device_losts_.fetch_add(1, std::memory_order_relaxed);
        GpuHealth::get().note(GpuFault::DeviceLost, GetTickCount64());
        composition_host().on_device_lost();
        shutdown(true);
        return true;
    }

    // Shared by every try_present failure path: falls back to GDI by unmounting ONLY the Canvas layer
    // (dev_/ctx_, the DComp device and any Timeline layer survive, P0-3).
    bool abort_canvas_to_gdi(HWND hwnd) noexcept {
        aborts_.fetch_add(1, std::memory_order_relaxed);
        if (is_attached_to(hwnd)) {
            detach(AttachOwner::None, true);
        }
        return false;
    }

    static bool read_dc_os_win_handles_seh(
        const uint8_t* dc_bytes,
        uint8_t**      out_os_win,
        HWND*          out_hwnd,
        HDC*           out_hdc,
        int32_t*       out_dc_flag,
        uint8_t*       out_os_win_ac
    ) noexcept {
        if (!dc_bytes || !out_os_win || !out_hwnd || !out_hdc || !out_dc_flag || !out_os_win_ac) return false;
        __try {
            uint8_t* os_win = *reinterpret_cast<uint8_t* const*>(dc_bytes + 0x50);
            if (!os_win) return false;
            *out_os_win    = os_win;
            *out_hwnd      = *reinterpret_cast<HWND const*>(os_win + 0xD0);
            *out_hdc       = *reinterpret_cast<HDC const*>(dc_bytes + 0x08);
            *out_dc_flag   = *reinterpret_cast<const int32_t*>(dc_bytes);
            *out_os_win_ac = *(os_win + 0xAC);
            return (*out_hwnd != nullptr && *out_hdc != nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool mark_os_win_painted_seh(uint8_t* os_win) noexcept {
        if (!os_win) return false;
        __try {
            *reinterpret_cast<int32_t*>(os_win + 0x198) = 1;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Headless test seams (csp_turbo_tests.exe with a mock CompositionHost backend and a fake HWND).
    bool debug_attach_and_present_for_test(HWND hwnd, const D3D11FlipRect& scope, AttachOwner owner) noexcept {
        if (!attach_scoped(hwnd, scope, owner) || !swap_chain_ || !tex_mirror_) return false;
        ID3D11Texture2D* back_buf = nullptr;
        if (FAILED(swap_chain_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf))) || !back_buf) {
            return false;
        }
        ctx_->CopyResource(back_buf, tex_mirror_);
        back_buf->Release();
        DXGI_PRESENT_PARAMETERS pp{};
        return on_canvas_presented(swap_chain_->Present1(0u, 0u, &pp));
    }
    void debug_fail_next_resize_for_test(HRESULT hr) noexcept  { debug_resize_hr_ = hr; }
    void debug_fail_next_present_for_test(HRESULT hr) noexcept { debug_present_hr_ = hr; }
    void debug_stamp_last_pl_state_for_test(
        uint64_t content_gen, uint64_t tile_seq, uint64_t proof_key = 0ULL,
        bool blank_white = false, bool all_surround = false, uint64_t ov_hash = 0ULL
    ) noexcept {
        last_pl_content_gen_  = content_gen;
        last_pl_tile_seq_     = tile_seq;
        last_pl_proof_key_    = proof_key;
        last_pl_blank_white_  = blank_white;
        last_pl_all_surround_ = all_surround;
        last_pl_ov_hash_      = ov_hash;
        last_pl_state_valid_  = true;
    }
    bool debug_warm_stale_for_test() const noexcept { return warm_pl_stale_; }

    // Reclaims idle GPU canvas slots, flushes/trims WDDM PrivateUsage, and when full-window
    // flip is disabled (`!keep_device`) tears down the idle D3D11 device + driver worker threads.
    // Engine 83 PR 1 (P0-3): the shared device is released ONLY when no CompositionHost layer is mounted and
    // no device user (Engine 72 / 82 / 83) is registered; otherwise this only trims driver memory.
    void shutdown_if_idle(bool keep_device) noexcept {
        if (attach_owner_.load(std::memory_order_acquire) != AttachOwner::None) return;
        release_idle_canvas_slots();
        const CompositionHost& host = host_ ? *host_ : own_host_;
        if (!keep_device && !host.any_layer_mounted() && !host.has_device_users()) {
            shutdown(false);
        } else {
            trim_device_memory();
        }
    }

    void request_full_sync() noexcept {
        full_sync_needed_ = true;
        last_pl_key_valid_ = false;
        mark_warm_playback_swapchain_stale();
    }

    // Attempt hardware D3D11 + DirectComposition flip-model presentation for hwnd.
    // Returns true if presented (caller MUST skip GDI ScreenBlit/StretchDIBits).
    // Returns false to fall back cleanly to GDI (detaching DComp if hwnd was active!).
    template <typename PoolT>
    bool try_present(
        void*                 dc_wrapper,
        const int32_t*        dst_pt,
        void*                 offscreen,
        const int32_t*        src_pt,
        const int32_t*        size_wh,
        double                scale,
        PoolT&                pool,
        uint32_t              max_threads,
        bool                  prefer_inline,
        bool                  hud_active_now,
        bool                  timeline_overlay_needed,
        D3D11FlipGdiOverlayFn gdi_overlay_fn,
        void*                 gdi_overlay_ctx,
        D3D11FlipTimings*     timings = nullptr,
        ViewportPixelProbe*   pixel_probe = nullptr,
        const GpuViewportFrameParams* gpu_vp = nullptr,
        const D3D11FlipRect*  protect_stale_vp_rc = nullptr,
        bool                  full_canvas_overlay = false
    ) noexcept {
        if (permanently_disabled_.load(std::memory_order_relaxed)) {
            return false;
        }
        static const int64_t s_freq = []() noexcept {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        LARGE_INTEGER t_entry{};
        if (timings) QueryPerformanceCounter(&t_entry);

        if (!dc_wrapper || !dst_pt || !offscreen || !src_pt || !size_wh ||
            !fn_get_w_ || !fn_get_h_ || !fn_get_tile_w_ || !fn_get_tile_h_ ||
            !fn_get_bpc_ || !fn_acc_ctor_ || !fn_acc_dtor_ || !fn_acc_lock_ ||
            !fn_acc_move_ || !fn_acc_rgb_ || g_in_parallel_for) {
            return false;
        }

        auto*    dc_bytes   = reinterpret_cast<uint8_t*>(dc_wrapper);
        uint8_t* os_win     = nullptr;
        HWND     hwnd       = nullptr;
        HDC      hdc        = nullptr;
        int32_t  dc_flag    = 0;
        uint8_t  os_win_ac  = 0u;
        if (!read_dc_os_win_handles_seh(dc_bytes, &os_win, &hwnd, &hdc, &dc_flag, &os_win_ac)) {
            return false;
        }

        // Never hijack D3D11/DComp away from a still-live attached primary frame onto a
        // secondary window or modal dialog (e.g. Preferences, Shortcut Settings, floating panels)!
        const HWND cur_attached = active_hwnd_.load(std::memory_order_acquire);
        if (cur_attached != nullptr && cur_attached != hwnd && IsWindow(cur_attached)) {
            return false;
        }
        if (cur_attached == nullptr) {
            const LONG_PTR st  = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR exs = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if (!is_d3d11_eligible_primary_window(hwnd, nullptr, st, exs, GetWindow(hwnd, GW_OWNER))) {
                return false;
            }
        }

        // Helper: if this HWND was already attached to DComp and we must fall back to GDI,
        // detach DComp first (preserving dev_/ctx_ so VRAM caches survive!) so GDI is visible!
        auto abort_to_gdi = [&]() noexcept -> bool {
            return abort_canvas_to_gdi(hwnd);
        };

        // Strict compatibility invariants (1:1 scale, same dst/src origin, 8-bit BGRX, non-layered, unlocked)
        if (scale != 1.0 || dst_pt[0] != src_pt[0] || dst_pt[1] != src_pt[1]) {
            return abort_to_gdi();
        }
        if (((os_win_ac & 0x80u) != 0u) && (dc_flag == 1)) {
            return abort_to_gdi();
        }
        if ((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0) {
            return abort_to_gdi();
        }
        if (fn_get_bpc_(offscreen) != 1 || !CanvasMtTurboEngine::offscreen_has_no_locks(offscreen)) {
            return abort_to_gdi();
        }

        const int32_t ow     = fn_get_w_(offscreen);
        const int32_t oh     = fn_get_h_(offscreen);
        const int32_t tile_w = fn_get_tile_w_(offscreen);
        const int32_t tile_h = fn_get_tile_h_(offscreen);
        if (ow <= 0 || oh <= 0 || tile_w < 64 || tile_h < 64) {
            return abort_to_gdi();
        }

        if (IsIconic(hwnd)) {
            mark_os_win_painted_seh(os_win);
            return true;
        }
        RECT cli{};
        if (!GetClientRect(hwnd, &cli)) {
            return abort_to_gdi();
        }
        const int32_t cli_w = cli.right - cli.left;
        const int32_t cli_h = cli.bottom - cli.top;
        if (cli_w <= 0 || cli_h <= 0 || cli_w > 16384 || cli_h > 16384) {
            return abort_to_gdi();
        }
        // Only attach on the unified full-window backing offscreen (never a tiny temporary scratch offscreen!)
        if (!is_attached_to(hwnd) && (ow < cli_w - 64 || oh < cli_h - 64)) {
            return false;
        }

        // Reject transformed HDCs (non-MM_TEXT or non-zero org)
        int32_t req_x0 = dst_pt[0];
        int32_t req_y0 = dst_pt[1];
        int32_t req_x1 = req_x0 + size_wh[0];
        int32_t req_y1 = req_y0 + size_wh[1];
        if (GetMapMode(hdc) != MM_TEXT) {
            return abort_to_gdi();
        }
        POINT wo{}, vo{};
        if (!GetWindowOrgEx(hdc, &wo) || !GetViewportOrgEx(hdc, &vo) ||
            wo.x != 0 || wo.y != 0 || vo.x != 0 || vo.y != 0) {
            return abort_to_gdi();
        }
        RECT clip_rc{};
        const int clip_type = GetClipBox(hdc, &clip_rc);
        if (clip_type == NULLREGION) {
            mark_os_win_painted_seh(os_win);
            return true;
        }
        if (clip_type == SIMPLEREGION || clip_type == COMPLEXREGION) {
            if (clip_rc.left   > req_x0) req_x0 = clip_rc.left;
            if (clip_rc.top    > req_y0) req_y0 = clip_rc.top;
            if (clip_rc.right  < req_x1) req_x1 = clip_rc.right;
            if (clip_rc.bottom < req_y1) req_y1 = clip_rc.bottom;
        }

        // Ensure device, DirectComposition target (topmost=FALSE), swapchain & mirror exist and match client size!
        if (!ensure_for_hwnd(hwnd, cli_w, cli_h)) {
            return abort_to_gdi();
        }

        const bool need_full_overlay_clean = full_canvas_overlay || prev_full_canvas_overlay_;
        const bool was_full_sync = full_sync_needed_ || need_full_overlay_clean;
        const bool need_top_hud_clean = hud_active_now || prev_hud_active_;
        const D3D11FlipRect up = compute_d3d11_upload_rect(
            req_x0, req_y0, req_x1, req_y1,
            ow, oh, swap_w_, swap_h_,
            was_full_sync, need_top_hud_clean
        );
        if (up.empty()) {
            mark_os_win_painted_seh(os_win);
            return true;
        }

        // Engine 72v2 (v3.7.52) + Engine 82 (GPU Playback Renderer): Hardware GPU Direct Viewport Transform path!
        // Uploads ONLY tiny non-canvas perimeter strips (rulers/scrollbars ~0.02ms),
        // then renders the full canvas quad + captured overlay lines directly on the GPU
        // into tex_mirror_rtv_ (~0.06ms), copies to backbuffer & Present1 (~0.06ms) -> <0.25ms TOTAL!
        const bool has_ext_srv = (gpu_vp && gpu_vp->active && gpu_vp->external_canvas_srv != nullptr);
        const bool procedural = (gpu_vp && gpu_vp->active && (gpu_vp->all_surround || gpu_vp->blank_white));
        if (gpu_vp && gpu_vp->active && (!was_full_sync || has_ext_srv || procedural) && has_gpu_vp_ready()) {
            ID3D11ShaderResourceView* canvas_srv = has_ext_srv ? gpu_vp->external_canvas_srv : nullptr;
            if (!canvas_srv && !procedural) {
                const D3D11FlipRect vis_rc = compute_gpu_vp_canvas_aabb(*gpu_vp);
                for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
                    const auto& s = canvas_slots_[i];
                    if (s.srv && s.src_off == gpu_vp->src_lvl0_off &&
                        s.w == gpu_vp->lvl0_w && s.h == gpu_vp->lvl0_h &&
                        s.content_gen == gpu_vp->content_gen &&
                        s.tiles.rect_all_uploaded(vis_rc)) {
                        canvas_srv = s.srv;
                        break;
                    }
                }
            }
            if (procedural || canvas_srv != nullptr) {
                const D3D11FlipRect vp_clip{ gpu_vp->clip_x0, gpu_vp->clip_y0, gpu_vp->clip_x1, gpu_vp->clip_y1 };
                D3D11FlipRect strips[4]{};
                D3D11FlipRect inner{};
                const int n_strips = compute_d3d11_perimeter_strips(up, vp_clip, strips, inner);
                if (!inner.empty()) {
                    LARGE_INTEGER t_after_prep{};
                    if (timings) QueryPerformanceCounter(&t_after_prep);

                    // 1. Upload ONLY tiny non-canvas perimeter strips (skipped on 60Hz ruler-paced frames when
                    //    no ruler rebuilt and the update rect is identical -> ~0.12ms total GPU present!)
                    const bool reuse_strips =
                        !was_full_sync &&
                        gpu_vp->skip_unchanged_strips &&
                        last_gpu_vp_up_.x0 == up.x0 && last_gpu_vp_up_.y0 == up.y0 &&
                        last_gpu_vp_up_.x1 == up.x1 && last_gpu_vp_up_.y1 == up.y1 &&
                        !last_gpu_vp_up_.empty();
                    if (!reuse_strips) {
                        for (int si = 0; si < n_strips; ++si) {
                            if (!upload_strip_inline(offscreen, strips[si], tile_w, tile_h)) {
                                return abort_to_gdi();
                            }
                        }
                        if (was_full_sync) full_sync_needed_ = false;
                        last_gpu_vp_up_ = up;
                    }

                    // 2. Render GPU canvas affine quad + GPU overlay guide lines/rects/texts strictly inside `inner`!
                    const uint32_t lines_drawn = render_gpu_viewport_to_mirror(*gpu_vp, canvas_srv, inner);
                    begin_gpu_vp_overlay_capture();
                    if (!vp_render_ok_ || !ctx_ || !swap_chain_ || !tex_mirror_) {
                        return abort_to_gdi();
                    }
                    LARGE_INTEGER t_after_copy{};
                    if (timings) QueryPerformanceCounter(&t_after_copy);

                    bool used_gdi = false;
                    if (gdi_overlay_fn && tex_mirror_surf_ && (hud_active_now || timeline_overlay_needed)) {
                        HDC surf_dc = nullptr;
                        if (SUCCEEDED(tex_mirror_surf_->GetDC(FALSE, &surf_dc)) && surf_dc) {
                            RECT dirty_rc{ up.x0, up.y0, up.x1, up.y1 };
                            gdi_overlay_fn(surf_dc, hwnd, dirty_rc, gdi_overlay_ctx);
                            tex_mirror_surf_->ReleaseDC(nullptr);
                            used_gdi = true;
                        }
                    }
                    prev_hud_active_ = hud_active_now;
                    prev_full_canvas_overlay_ = full_canvas_overlay;

                    ID3D11Texture2D* back_buf = nullptr;
                    HRESULT hr_buf = swap_chain_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf));
                    if (FAILED(hr_buf) || !back_buf) {
                        handle_device_lost_hr(hr_buf);
                        return abort_to_gdi();
                    }
                    ctx_->CopyResource(back_buf, tex_mirror_);
                    back_buf->Release();

                    DXGI_PRESENT_PARAMETERS pp{};
                    HRESULT hr_pres = swap_chain_->Present1(0u, 0u, &pp);
                    if (!on_canvas_presented(hr_pres)) {
                        return abort_to_gdi();
                    }
                    maybe_dump_live_gpu_vp_bmp();
                    DXGI_FRAME_STATISTICS fs{};
                    HRESULT hr_fs = swap_chain_->GetFrameStatistics(&fs);

                    presents_.fetch_add(1, std::memory_order_relaxed);
                    gpu_vp_presents_.fetch_add(1, std::memory_order_relaxed);
                    gpu_vp_lines_total_.fetch_add(lines_drawn, std::memory_order_relaxed);
                    if (used_gdi) gdi_overlay_hits_.fetch_add(1, std::memory_order_relaxed);
                    mark_os_win_painted_seh(os_win);

                    if (timings) {
                        LARGE_INTEGER t_done{};
                        QueryPerformanceCounter(&t_done);
                        timings->prep_us      = (t_after_prep.QuadPart > t_entry.QuadPart)
                            ? static_cast<uint64_t>(((t_after_prep.QuadPart - t_entry.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                        timings->copy_us      = (t_after_copy.QuadPart > t_after_prep.QuadPart)
                            ? static_cast<uint64_t>(((t_after_copy.QuadPart - t_after_prep.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                        timings->present_us   = (t_done.QuadPart > t_after_copy.QuadPart)
                            ? static_cast<uint64_t>(((t_done.QuadPart - t_after_copy.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                        timings->area_px      = up.area();
                        timings->full_sync    = false;
                        timings->used_gdi     = used_gdi;
                        timings->used_gpu_vp  = true;
                        timings->gpu_vp_lines = lines_drawn;
                        timings->dxgi_hr      = static_cast<uint32_t>(hr_fs);
                        if (SUCCEEDED(hr_fs)) {
                            timings->dxgi_p_cnt = fs.PresentCount;
                            timings->dxgi_p_ref = fs.PresentRefreshCount;
                            timings->dxgi_s_ref = fs.SyncRefreshCount;
                            timings->dxgi_sqpc  = static_cast<uint64_t>(fs.SyncQPCTime.QuadPart);
                        }
                    }
                    return true;
                }
            }
        }

        // Engine 72v2 Stale-Viewport Guard (v3.7.54):
        // When a prior GPU Direct Viewport frame bypassed CPU CanvasViewRenderer::Paint,
        // CSP's CPU window backing offscreen still holds pre-gesture canvas pixels inside
        // *protect_stale_vp_rc. If a non-canvas WM_PAINT fires (e.g. ruler/chrome settle,
        // hover, or raw Win32 InvalidateRect without calling CanvasViewRenderer::Paint),
        // upload ONLY the non-canvas perimeter strips and preserve tex_mirror_'s latest
        // GPU-rendered canvas pixels untouched — eliminating 100% of stale jump-back flashes!
        if (!was_full_sync && protect_stale_vp_rc && !protect_stale_vp_rc->empty()) {
            D3D11FlipRect p_strips[4]{};
            D3D11FlipRect p_inner{};
            const int n_pstrips = compute_d3d11_perimeter_strips(up, *protect_stale_vp_rc, p_strips, p_inner);
            if (!p_inner.empty()) {
                LARGE_INTEGER t_after_prep{};
                if (timings) QueryPerformanceCounter(&t_after_prep);

                for (int si = 0; si < n_pstrips; ++si) {
                    if (!upload_strip_inline(offscreen, p_strips[si], tile_w, tile_h)) {
                        return abort_to_gdi();
                    }
                }
                last_gpu_vp_up_ = D3D11FlipRect{};
                LARGE_INTEGER t_after_copy{};
                if (timings) QueryPerformanceCounter(&t_after_copy);

                bool used_gdi = false;
                if (gdi_overlay_fn && tex_mirror_surf_ && (hud_active_now || timeline_overlay_needed)) {
                    HDC surf_dc = nullptr;
                    if (SUCCEEDED(tex_mirror_surf_->GetDC(FALSE, &surf_dc)) && surf_dc) {
                        RECT dirty_rc{ up.x0, up.y0, up.x1, up.y1 };
                        gdi_overlay_fn(surf_dc, hwnd, dirty_rc, gdi_overlay_ctx);
                        tex_mirror_surf_->ReleaseDC(nullptr);
                        used_gdi = true;
                    }
                }
                prev_hud_active_ = hud_active_now;

                ID3D11Texture2D* back_buf = nullptr;
                HRESULT hr_buf = swap_chain_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf));
                if (FAILED(hr_buf) || !back_buf) {
                    handle_device_lost_hr(hr_buf);
                    return abort_to_gdi();
                }
                ctx_->CopyResource(back_buf, tex_mirror_);
                back_buf->Release();

                DXGI_PRESENT_PARAMETERS pp{};
                HRESULT hr_pres = swap_chain_->Present1(0u, 0u, &pp);
                if (!on_canvas_presented(hr_pres)) {
                    return abort_to_gdi();
                }
                DXGI_FRAME_STATISTICS fs{};
                HRESULT hr_fs = swap_chain_->GetFrameStatistics(&fs);

                presents_.fetch_add(1, std::memory_order_relaxed);
                stale_vp_guards_.fetch_add(1, std::memory_order_relaxed);
                if (used_gdi) gdi_overlay_hits_.fetch_add(1, std::memory_order_relaxed);
                mark_os_win_painted_seh(os_win);

                if (timings) {
                    LARGE_INTEGER t_done{};
                    QueryPerformanceCounter(&t_done);
                    timings->prep_us    = (t_after_prep.QuadPart > t_entry.QuadPart)
                        ? static_cast<uint64_t>(((t_after_prep.QuadPart - t_entry.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                    timings->copy_us    = (t_after_copy.QuadPart > t_after_prep.QuadPart)
                        ? static_cast<uint64_t>(((t_after_copy.QuadPart - t_after_prep.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                    timings->present_us = (t_done.QuadPart > t_after_copy.QuadPart)
                        ? static_cast<uint64_t>(((t_done.QuadPart - t_after_copy.QuadPart) * 1000000LL) / s_freq) : 0ULL;
                    timings->area_px    = up.area();
                    timings->full_sync  = false;
                    timings->used_gdi   = used_gdi;
                    timings->dxgi_hr    = static_cast<uint32_t>(hr_fs);
                    if (SUCCEEDED(hr_fs)) {
                        timings->dxgi_p_cnt = fs.PresentCount;
                        timings->dxgi_p_ref = fs.PresentRefreshCount;
                        timings->dxgi_s_ref = fs.SyncRefreshCount;
                        timings->dxgi_sqpc  = static_cast<uint64_t>(fs.SyncQPCTime.QuadPart);
                    }
                }
                return true;
            }
        }

        // From here on the picture comes from CSP's window buffer. For a GPU frame CSP did not paint it, so it is old:
        // refuse, and the caller has the CPU paint. The swapchain stays; it shows the last good frame until then.
        if (gpu_vp && gpu_vp->active) return false;

        const uint32_t slot = stage_slot_;
        stage_slot_ = (stage_slot_ + 1u) % kStagingCount;
        ID3D11Texture2D* stage_tex = upload_tex_[slot];
        if (!stage_tex) return abort_to_gdi();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr_map = ctx_->Map(stage_tex, 0, D3D11_MAP_WRITE, 0, &mapped);
        if (FAILED(hr_map) || !mapped.pData || (mapped.RowPitch & 3u) != 0u ||
            mapped.RowPitch < static_cast<UINT>(up.width()) * 4u) {
            if (SUCCEEDED(hr_map)) ctx_->Unmap(stage_tex, 0);
            handle_device_lost_hr(hr_map);
            return abort_to_gdi();
        }

        LARGE_INTEGER t_after_prep{};
        if (timings) QueryPerformanceCounter(&t_after_prep);

        const int32_t up_w = up.width();
        const int32_t up_h = up.height();
        const int64_t up_area = up.area();
        const int32_t dst_stride_px = static_cast<int32_t>(mapped.RowPitch >> 2);
        uint32_t*     dst_bits      = reinterpret_cast<uint32_t*>(mapped.pData);

        int32_t by0[kMaxBands]{}, by1[kMaxBands]{};
        const int64_t mt_min_area = prefer_inline ? 1572864LL : 786432LL;
        int32_t nb = 1;
        if (up_area < mt_min_area || max_threads <= 1) {
            by0[0] = up.y0;
            by1[0] = up.y1;
        } else {
            const uint32_t phys_cap = std::min<uint32_t>(detect_physical_core_count(), static_cast<uint32_t>(kMaxBands));
            const int32_t req_bands = static_cast<int32_t>(std::min<uint32_t>(max_threads, phys_cap));
            nb = split_tile_aligned_bands(up.y0, up.y1, tile_h, req_bands, by0, by1);
            if (nb < 1) {
                ctx_->Unmap(stage_tex, 0);
                return abort_to_gdi();
            }
        }

        // Write-only staging memory (CPU never reads back; GPU DMA reads it): NT stores bypass RFO
        // cacheline loads on large uploads (>= 1MPx), cutting DRAM traffic in half!
        const bool want_nt = (up_area >= 1048576LL);
        if (pixel_probe) {
            pixel_probe->configure_for_rect(up.x0, up.y0, up.x1, up.y1);
        }

        struct UploadCtx {
            AccCtorFn           fn_ctor;
            AccDtorFn           fn_dtor;
            AccLockFn           fn_lock;
            AccMoveFn           fn_move;
            AccRgbFn            fn_rgb;
            void*               offscreen;
            uint32_t*           dst_bits;
            int32_t             dst_stride_px;
            int32_t             cx0, cy0, cx1;
            int32_t             tile_w, tile_h;
            const int32_t*      by0;
            const int32_t*      by1;
            bool                want_nt;
            ViewportPixelProbe* probe;
            std::atomic<int32_t> abort_flag{0};
            std::atomic<int32_t> did_nt{0};
        } uctx{
            fn_acc_ctor_, fn_acc_dtor_, fn_acc_lock_, fn_acc_move_, fn_acc_rgb_,
            offscreen, dst_bits, dst_stride_px, up.x0, up.y0, up.x1, tile_w, tile_h, by0, by1, want_nt, pixel_probe
        };

        auto copy_band = [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<UploadCtx*>(p);
            if (c->abort_flag.load(std::memory_order_relaxed) != 0) return;

            const int32_t band_y0 = c->by0[idx];
            const int32_t band_y1 = c->by1[idx];
            const int32_t lock_rc[4] = { c->cx0, band_y0, c->cx1, band_y1 };

            alignas(16) uint8_t acc[0x180]{};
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

            bool local_nt = false;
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

                    if (c->probe && c->probe->active) {
                        c->probe->sample_tile(rgb, cur->rgb_stride, ix0, iy0, w, h);
                    }
                    uint32_t* dst = c->dst_bits
                                  + static_cast<int64_t>(iy0 - c->cy0) * c->dst_stride_px
                                  + (ix0 - c->cx0);
                    if (copy_bgrx_tile_rows_avx2(rgb, cur->rgb_stride, dst, c->dst_stride_px, w, h, c->want_nt)) {
                        local_nt = true;
                    }
                }
            }

            c->fn_dtor(acc);
            if (local_nt) c->did_nt.store(1, std::memory_order_relaxed);
        };

        if (nb >= 2) {
            pool.dispatch(nb, copy_band, &uctx, max_threads);
        } else {
            copy_band(&uctx, 0);
        }

        if (uctx.did_nt.load(std::memory_order_relaxed) != 0) {
            _mm_sfence();
        }
        ctx_->Unmap(stage_tex, 0);

        if (uctx.abort_flag.load(std::memory_order_relaxed) != 0) {
            return abort_to_gdi();
        }

        LARGE_INTEGER t_after_copy{};
        if (timings) QueryPerformanceCounter(&t_after_copy);

        // Upload dirty sub-rect from staging RAM -> persistent RTX 5070 VRAM mirror texture
        D3D11_BOX src_box{};
        src_box.left   = 0u;
        src_box.top    = 0u;
        src_box.front  = 0u;
        src_box.right  = static_cast<UINT>(up_w);
        src_box.bottom = static_cast<UINT>(up_h);
        src_box.back   = 1u;
        ctx_->CopySubresourceRegion(
            tex_mirror_, 0u,
            static_cast<UINT>(up.x0), static_cast<UINT>(up.y0), 0u,
            stage_tex, 0u, &src_box
        );

        // Draw CSP-Turbo's GDI HUD pills / Timeline Temp Loop ruler overlay onto tex_mirror_
        // ONLY when active or overlapping (0 GetDC calls on 100% of normal pan/zoom/brush frames!).
        bool used_gdi = false;
        if (gdi_overlay_fn && tex_mirror_surf_ && (hud_active_now || timeline_overlay_needed || was_full_sync)) {
            HDC surf_dc = nullptr;
            if (SUCCEEDED(tex_mirror_surf_->GetDC(FALSE, &surf_dc)) && surf_dc) {
                RECT dirty_rc{ up.x0, up.y0, up.x1, up.y1 };
                gdi_overlay_fn(surf_dc, hwnd, dirty_rc, gdi_overlay_ctx);
                tex_mirror_surf_->ReleaseDC(nullptr);
                used_gdi = true;
            }
        }
        prev_hud_active_ = hud_active_now;
        prev_full_canvas_overlay_ = full_canvas_overlay;

        // Copy VRAM mirror -> swapchain backbuffer (~0.04ms GPU time on RTX 5070) and hardware Flip-Present!
        ID3D11Texture2D* back_buf = nullptr;
        HRESULT hr_buf = swap_chain_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf));
        if (FAILED(hr_buf) || !back_buf) {
            handle_device_lost_hr(hr_buf);
            return abort_to_gdi();
        }
        ctx_->CopyResource(back_buf, tex_mirror_);
        back_buf->Release();

        const bool first_mount = !canvas_lease_.mounted();
        DXGI_PRESENT_PARAMETERS pp{};
        HRESULT hr_pres = swap_chain_->Present1(0u, 0u, &pp);
        if (SUCCEEDED(hr_pres) && first_mount && ctx_) {
            // Ensure GPU draw + CopyResource + Present1 command buffer reaches WDDM before
            // CompositionHost::mount_slot() AddVisual+Commit exposes the visual to DWM.
            ctx_->Flush();
        }
        if (!on_canvas_presented(hr_pres)) {
            return abort_to_gdi();
        }
        DXGI_FRAME_STATISTICS fs{};
        HRESULT hr_fs = swap_chain_->GetFrameStatistics(&fs);

        if (was_full_sync) {
            full_sync_needed_ = false;
            full_syncs_.fetch_add(1, std::memory_order_relaxed);
        }
        last_gpu_vp_up_ = D3D11FlipRect{};
        presents_.fetch_add(1, std::memory_order_relaxed);
        if (used_gdi) gdi_overlay_hits_.fetch_add(1, std::memory_order_relaxed);
        mark_os_win_painted_seh(os_win);

        if (timings) {
            LARGE_INTEGER t_done{};
            QueryPerformanceCounter(&t_done);
            timings->prep_us    = (t_after_prep.QuadPart > t_entry.QuadPart)
                ? static_cast<uint64_t>(((t_after_prep.QuadPart - t_entry.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->copy_us    = (t_after_copy.QuadPart > t_after_prep.QuadPart)
                ? static_cast<uint64_t>(((t_after_copy.QuadPart - t_after_prep.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->present_us = (t_done.QuadPart > t_after_copy.QuadPart)
                ? static_cast<uint64_t>(((t_done.QuadPart - t_after_copy.QuadPart) * 1000000LL) / s_freq) : 0ULL;
            timings->area_px    = up_area;
            timings->full_sync  = was_full_sync;
            timings->used_gdi   = used_gdi;
            timings->dxgi_hr    = static_cast<uint32_t>(hr_fs);
            if (SUCCEEDED(hr_fs)) {
                timings->dxgi_p_cnt = fs.PresentCount;
                timings->dxgi_p_ref = fs.PresentRefreshCount;
                timings->dxgi_s_ref = fs.SyncRefreshCount;
                timings->dxgi_sqpc  = static_cast<uint64_t>(fs.SyncQPCTime.QuadPart);
            }
        }
        return true;
    }

    uint64_t presents_count()     const noexcept { return presents_.load(std::memory_order_relaxed); }
    uint64_t full_syncs_count()   const noexcept { return full_syncs_.load(std::memory_order_relaxed); }
    uint64_t aborts_count()       const noexcept { return aborts_.load(std::memory_order_relaxed); }
    uint64_t gdi_overlays_count() const noexcept { return gdi_overlay_hits_.load(std::memory_order_relaxed); }
    uint32_t last_fail_step()     const noexcept { return last_fail_step_.load(std::memory_order_relaxed); }
    uint32_t last_fail_hr()       const noexcept { return last_fail_hr_.load(std::memory_order_relaxed); }
    double   query_dcomp_hz()     const noexcept {
        const CompositionHost& host = host_ ? *host_ : own_host_;
        if (!host.has_dcomp_device()) return 0.0;
        DCOMPOSITION_FRAME_STATISTICS dfs{};
        if (FAILED(host.frame_statistics(&dfs)) || dfs.currentCompositionRate.Denominator == 0u) {
            return 0.0;
        }
        return static_cast<double>(dfs.currentCompositionRate.Numerator) /
               static_cast<double>(dfs.currentCompositionRate.Denominator);
    }

    // Headless unit-test smoke check: verifies D3D11 device + staging upload + GDI-compatible
    // mirror + CopySubresourceRegion + IDXGISurface1::GetDC without opening ANY visible window!
    // PR 2B: proofed views need the precompiled proof variant of vp_ps_ (E82 keeps them Stock otherwise).
    bool     proof_ps_ready() const noexcept { return vp_proof_ps_ != nullptr; }
    uint64_t proof_draws() const noexcept { return gpu_vp_proof_draws_.load(std::memory_order_relaxed); }

    // PR 2B (T10): renders a 16x16 canvas texture (`canvas_rgba` = R | G<<8 | B<<16 | A<<24, premultiplied like
    // the E82 frame) at client (16, 16) of a 64x64 target through the REAL vp_ps_ path (build_vp_cb +
    // render_gpu_viewport_to_mirror, checker 4 px: A = 240, B = 180, surround 40/50/60), with the proof LUT
    // `proof_srv` (grid `proof_n`, nullptr = no proofing). Returns the 64x64 BGRA readback.
    static bool debug_render_vp_canvas(ID3D11Device* dev, ID3D11DeviceContext* ctx, const uint32_t* canvas_rgba,
                                       ID3D11ShaderResourceView* proof_srv, uint32_t proof_n,
                                       std::vector<uint32_t>& out_bgra64, bool& out_used_proof) noexcept {
        out_bgra64.clear();
        out_used_proof = false;
        if (!dev || !ctx || !canvas_rgba) return false;
        D3D11FlipPresenter tmp;
        tmp.dev_ = dev;
        tmp.ctx_ = ctx;
        bool ok = tmp.init_gpu_vp_shaders();
        ID3D11Texture2D* rt_tex = nullptr; ID3D11RenderTargetView* rt_view = nullptr;
        ID3D11Texture2D* src_tex = nullptr; ID3D11ShaderResourceView* src_srv = nullptr;
        ID3D11Texture2D* rb_tex = nullptr;
        if (ok) {
            D3D11_TEXTURE2D_DESC rtd{};
            rtd.Width = 64; rtd.Height = 64; rtd.MipLevels = 1; rtd.ArraySize = 1;
            rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rtd.SampleDesc.Count = 1;
            rtd.Usage = D3D11_USAGE_DEFAULT; rtd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ok = SUCCEEDED(dev->CreateTexture2D(&rtd, nullptr, &rt_tex)) && SUCCEEDED(dev->CreateRenderTargetView(rt_tex, nullptr, &rt_view));
            D3D11_TEXTURE2D_DESC sd2{};
            sd2.Width = 16; sd2.Height = 16; sd2.MipLevels = 1; sd2.ArraySize = 1;
            sd2.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd2.SampleDesc.Count = 1;
            sd2.Usage = D3D11_USAGE_DEFAULT; sd2.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init_d{ canvas_rgba, 16 * 4, 0 };
            ok = ok && SUCCEEDED(dev->CreateTexture2D(&sd2, &init_d, &src_tex)) && SUCCEEDED(dev->CreateShaderResourceView(src_tex, nullptr, &src_srv));
            D3D11_TEXTURE2D_DESC rbd = rtd;
            rbd.Usage = D3D11_USAGE_STAGING; rbd.BindFlags = 0; rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ok = ok && SUCCEEDED(dev->CreateTexture2D(&rbd, nullptr, &rb_tex));
        }
        if (ok) {
            tmp.tex_mirror_rtv_ = rt_view;
            tmp.swap_w_ = 64; tmp.swap_h_ = 64;
            GpuViewportFrameParams p{};
            p.active = true;
            p.clip_x0 = 0; p.clip_y0 = 0; p.clip_x1 = 64; p.clip_y1 = 64;
            p.origin_x = 16; p.origin_y = 16;
            p.matrix6[0] = 1.0; p.matrix6[4] = 1.0;
            p.mip_scale = 1.0; p.zoom_scale = 1.0; p.half_px_center = 1; p.checker_sz = 4;
            p.surround_rgb[0] = 40; p.surround_rgb[1] = 50; p.surround_rgb[2] = 60;
            p.checker_a_rgb[0] = p.checker_a_rgb[1] = p.checker_a_rgb[2] = 240;
            p.checker_b_rgb[0] = p.checker_b_rgb[1] = p.checker_b_rgb[2] = 180;
            p.lvl0_w = 16; p.lvl0_h = 16;
            p.external_canvas_srv = src_srv; p.ext_w = 16; p.ext_h = 16;
            p.proof_lut_srv = proof_srv; p.proof_lut_n = proof_n;
            const uint64_t d0 = tmp.proof_draws();
            tmp.render_gpu_viewport_to_mirror(p, src_srv, D3D11FlipRect{ 0, 0, 64, 64 });
            out_used_proof = tmp.proof_draws() != d0;
            ctx->CopyResource(rb_tex, rt_tex);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(rb_tex, 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
                bool resized = false;
                try {
                    out_bgra64.resize(64u * 64u);
                    resized = true;
                } catch (...) {
                    resized = false;
                }
                if (resized) {
                    for (uint32_t y = 0u; y < 64u; ++y)
                        std::memcpy(out_bgra64.data() + y * 64u, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, 256u);
                } else {
                    ok = false;
                }
                ctx->Unmap(rb_tex, 0);
            } else {
                ok = false;
            }
            tmp.tex_mirror_rtv_ = nullptr;
        }
        if (rb_tex)  rb_tex->Release();
        if (src_srv) src_srv->Release();
        if (src_tex) src_tex->Release();
        if (rt_view) rt_view->Release();
        if (rt_tex)  rt_tex->Release();
        tmp.release_gpu_vp_resources();
        tmp.dev_ = nullptr; tmp.ctx_ = nullptr;
        return ok;
    }

    static bool run_headless_smoke_test(uint32_t& out_fail_step, uint32_t& out_hr) noexcept {
        out_fail_step = 0; out_hr = 0;
        HMODULE h11 = LoadLibraryW(L"d3d11.dll");
        if (!h11) { out_fail_step = 1; return false; }
        auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"));
        if (!fn_create) { out_fail_step = 2; return false; }

        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        HRESULT hr = fn_create(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION,
            &dev, &fl, &ctx
        );
        if (FAILED(hr) || !dev || !ctx) {
            out_fail_step = 3; out_hr = static_cast<uint32_t>(hr);
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            return false;
        }

        D3D11_TEXTURE2D_DESC md{};
        md.Width = 256; md.Height = 256; md.MipLevels = 1; md.ArraySize = 1;
        md.Format = DXGI_FORMAT_B8G8R8A8_UNORM; md.SampleDesc.Count = 1;
        md.Usage = D3D11_USAGE_DEFAULT;
        md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        md.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
        ID3D11Texture2D* mirror = nullptr;
        hr = dev->CreateTexture2D(&md, nullptr, &mirror);
        if (FAILED(hr) || !mirror) {
            out_fail_step = 4; out_hr = static_cast<uint32_t>(hr);
            ctx->Release(); dev->Release();
            return false;
        }

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = 256; sd.Height = 256; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Texture2D* stage = nullptr;
        hr = dev->CreateTexture2D(&sd, nullptr, &stage);
        if (FAILED(hr) || !stage) {
            out_fail_step = 5; out_hr = static_cast<uint32_t>(hr);
            mirror->Release(); ctx->Release(); dev->Release();
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = ctx->Map(stage, 0, D3D11_MAP_WRITE, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            out_fail_step = 6; out_hr = static_cast<uint32_t>(hr);
            stage->Release(); mirror->Release(); ctx->Release(); dev->Release();
            return false;
        }
        std::memset(mapped.pData, 0x7F, static_cast<size_t>(mapped.RowPitch) * 64u);
        ctx->Unmap(stage, 0);

        D3D11_BOX box{ 0, 0, 0, 64, 64, 1 };
        ctx->CopySubresourceRegion(mirror, 0, 16, 16, 0, stage, 0, &box);

        IDXGISurface1* surf1 = nullptr;
        hr = mirror->QueryInterface(__uuidof(IDXGISurface1), reinterpret_cast<void**>(&surf1));
        if (FAILED(hr) || !surf1) {
            out_fail_step = 7; out_hr = static_cast<uint32_t>(hr);
            stage->Release(); mirror->Release(); ctx->Release(); dev->Release();
            return false;
        }
        HDC sdc = nullptr;
        hr = surf1->GetDC(FALSE, &sdc);
        if (FAILED(hr) || !sdc) {
            out_fail_step = 8; out_hr = static_cast<uint32_t>(hr);
            surf1->Release(); stage->Release(); mirror->Release(); ctx->Release(); dev->Release();
            return false;
        }
        surf1->ReleaseDC(nullptr);
        surf1->Release();
        stage->Release();
        mirror->Release();

        // Engine 72v2 WARP Headless Shader + Affine Viewport + Overlay Quad Readback Verification!
        {
            D3D11FlipPresenter tmp;
            tmp.dev_ = dev;
            tmp.ctx_ = ctx;
            if (!tmp.init_gpu_vp_shaders()) {
                out_fail_step = 20; out_hr = tmp.last_fail_hr_.load(std::memory_order_relaxed);
                tmp.dev_ = nullptr; tmp.ctx_ = nullptr;
                ctx->Release(); dev->Release();
                return false;
            }
            // Create 64x64 RT mirror + 16x16 source texture (left half red, right half green, top-left transparent!)
            D3D11_TEXTURE2D_DESC rtd{};
            rtd.Width = 64; rtd.Height = 64; rtd.MipLevels = 1; rtd.ArraySize = 1;
            rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rtd.SampleDesc.Count = 1;
            rtd.Usage = D3D11_USAGE_DEFAULT; rtd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ID3D11Texture2D* rt_tex = nullptr;
            ID3D11RenderTargetView* rt_view = nullptr;
            hr = dev->CreateTexture2D(&rtd, nullptr, &rt_tex);
            if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(rt_tex, nullptr, &rt_view);

            uint32_t src_px[16 * 16]{};
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    if (x < 8 && y < 8) src_px[y * 16 + x] = 0x00000000u;      // transparent -> checkerboard
                    else if (x < 8)     src_px[y * 16 + x] = 0xFFFF0000u;      // opaque RED (BGRA)
                    else                src_px[y * 16 + x] = 0xFF00FF00u;      // opaque GREEN (BGRA)
                }
            }
            D3D11_TEXTURE2D_DESC std2{};
            std2.Width = 16; std2.Height = 16; std2.MipLevels = 1; std2.ArraySize = 1;
            std2.Format = DXGI_FORMAT_B8G8R8A8_UNORM; std2.SampleDesc.Count = 1;
            std2.Usage = D3D11_USAGE_DEFAULT; std2.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init_d{ src_px, 16 * 4, 0 };
            ID3D11Texture2D* src_tex = nullptr;
            ID3D11ShaderResourceView* src_srv = nullptr;
            if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&std2, &init_d, &src_tex);
            if (SUCCEEDED(hr)) hr = dev->CreateShaderResourceView(src_tex, nullptr, &src_srv);

            D3D11_TEXTURE2D_DESC rbd = rtd;
            rbd.Usage = D3D11_USAGE_STAGING; rbd.BindFlags = 0; rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* rb_tex = nullptr;
            if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&rbd, nullptr, &rb_tex);

            bool px_ok = false;
            if (SUCCEEDED(hr) && rt_tex && rt_view && src_srv && rb_tex) {
                tmp.tex_mirror_rtv_ = rt_view;
                tmp.swap_w_ = 64; tmp.swap_h_ = 64;

                GpuViewportFrameParams p{};
                p.active = true;
                p.clip_x0 = 0; p.clip_y0 = 0; p.clip_x1 = 64; p.clip_y1 = 64;
                p.origin_x = 16; p.origin_y = 16; // canvas sits at [16..32) x [16..32)!
                p.matrix6[0] = 1.0; p.matrix6[1] = 0.0; p.matrix6[2] = 0.0;
                p.matrix6[3] = 0.0; p.matrix6[4] = 1.0; p.matrix6[5] = 0.0;
                p.mip_scale = 1.0; p.zoom_scale = 1.0; p.half_px_center = 1; p.checker_sz = 4;
                p.surround_rgb[0] = 40; p.surround_rgb[1] = 50; p.surround_rgb[2] = 60;
                p.checker_a_rgb[0] = 240; p.checker_a_rgb[1] = 240; p.checker_a_rgb[2] = 240;
                p.checker_b_rgb[0] = 180; p.checker_b_rgb[1] = 180; p.checker_b_rgb[2] = 180;
                p.lvl0_w = 16; p.lvl0_h = 16;
                p.window_off = reinterpret_cast<void*>(0x1234);

                // Also draw a pure BLUE horizontal guide line at y=50, x=10..54!
                const int32_t lclip[4] = { 0, 0, 64, 64 };
                tmp.begin_gpu_vp_overlay_capture();
                tmp.record_gpu_overlay_line(10.0f, 50.0f, 54.0f, 50.0f, lclip, 2, 0, 0, 255, 255, p.window_off);

                const D3D11FlipRect inner{ 0, 0, 64, 64 };
                const uint32_t ld = tmp.render_gpu_viewport_to_mirror(p, src_srv, inner);
                ctx->CopyResource(rb_tex, rt_tex);
                D3D11_MAPPED_SUBRESOURCE rm{};
                if (ld == 1u && SUCCEEDED(ctx->Map(rb_tex, 0, D3D11_MAP_READ, 0, &rm)) && rm.pData) {
                    auto px_at = [&](int x, int y) -> uint32_t {
                        return *reinterpret_cast<const uint32_t*>(
                            reinterpret_cast<const uint8_t*>(rm.pData) + static_cast<size_t>(y) * rm.RowPitch + x * 4);
                    };
                    // (4,4) = surround (R=40, G=50, B=60)
                    const uint32_t p_sur = px_at(4, 4);
                    // (18,18) = transparent canvas -> checker_a (240,240,240) since (18/4)^(18/4) == 0
                    const uint32_t p_chk = px_at(18, 18);
                    // (18,26) = opaque RED (R=255, G=0, B=0)
                    const uint32_t p_red = px_at(18, 26);
                    // (26,26) = opaque GREEN (R=0, G=255, B=0)
                    const uint32_t p_grn = px_at(26, 26);
                    // (30,50) = overlay BLUE line (R=0, G=0, B=255)
                    const uint32_t p_blu = px_at(30, 50);
                    // CSP plot_thick t=2 at y=50.0 stamps rows {50, 51}: row 49 stays surround.
                    const uint32_t p_b51 = px_at(30, 51);
                    const uint32_t p_b49 = px_at(30, 49);
                    ctx->Unmap(rb_tex, 0);

                    auto near_bgr = [](uint32_t bgra, int r, int g, int b) -> bool {
                        const int pb = static_cast<int>(bgra & 0xFFu);
                        const int pg = static_cast<int>((bgra >> 8) & 0xFFu);
                        const int pr = static_cast<int>((bgra >> 16) & 0xFFu);
                        return std::abs(pr - r) <= 2 && std::abs(pg - g) <= 2 && std::abs(pb - b) <= 2;
                    };
                    px_ok = near_bgr(p_sur, 40, 50, 60) &&
                            near_bgr(p_chk, 240, 240, 240) &&
                            near_bgr(p_red, 255, 0, 0) &&
                            near_bgr(p_grn, 0, 255, 0) &&
                            near_bgr(p_blu, 0, 0, 255) &&
                            near_bgr(p_b51, 0, 0, 255) &&
                            near_bgr(p_b49, 40, 50, 60);

                    // Engine 82 PR 1B: the unified ViewMap on the GPU (vp_ps_) -- FrameWindow origin,
                    // blank-white view and HiDPI must land the same canvas pixels on the same texels.
                    auto render_probe = [&](const GpuViewportFrameParams& q, const int (*pts)[2], uint32_t* out, int n) -> bool {
                        tmp.render_gpu_viewport_to_mirror(q, q.external_canvas_srv, inner);
                        ctx->CopyResource(rb_tex, rt_tex);
                        D3D11_MAPPED_SUBRESOURCE qm{};
                        if (FAILED(ctx->Map(rb_tex, 0, D3D11_MAP_READ, 0, &qm)) || !qm.pData) return false;
                        for (int i = 0; i < n; ++i) {
                            out[i] = *reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<const uint8_t*>(qm.pData) + static_cast<size_t>(pts[i][1]) * qm.RowPitch + pts[i][0] * 4);
                        }
                        ctx->Unmap(rb_tex, 0);
                        return true;
                    };
                    if (px_ok) {
                        // (a) 16x16 FrameWindow at canvas origin (16,16) of a 32x32 canvas, view origin 0.
                        GpuViewportFrameParams qa = p;
                        qa.origin_x = 0; qa.origin_y = 0;
                        qa.lvl0_w = 32; qa.lvl0_h = 32;
                        qa.external_canvas_srv = src_srv;
                        qa.ext_w = 16; qa.ext_h = 16; qa.ext_org_x = 16; qa.ext_org_y = 16;
                        const int pa[3][2] = { { 18, 26 }, { 26, 26 }, { 40, 40 } };
                        uint32_t va[3]{};
                        px_ok = render_probe(qa, pa, va, 3) &&
                                near_bgr(va[0], 255, 0, 0) && near_bgr(va[1], 0, 255, 0) && near_bgr(va[2], 40, 50, 60);
                    }
                    if (px_ok) {
                        // (b) blank-white (+0x1330): canvas area white, surround untouched, no texture needed.
                        GpuViewportFrameParams qb = p;
                        qb.blank_white = true;
                        qb.external_canvas_srv = nullptr;
                        const int pb_[3][2] = { { 18, 26 }, { 26, 18 }, { 4, 4 } };
                        uint32_t vb[3]{};
                        px_ok = render_probe(qb, pb_, vb, 3) &&
                                near_bgr(vb[0], 255, 255, 255) && near_bgr(vb[1], 255, 255, 255) && near_bgr(vb[2], 40, 50, 60);
                    }
                    if (px_ok) {
                        // (c) HiDPI 2.0: view = (client - origin) * 2 + hc, so the 16 px canvas covers client [16, 24).
                        GpuViewportFrameParams qc = p;
                        qc.dpi_scale = 2.0;
                        qc.external_canvas_srv = src_srv;
                        const int pc[3][2] = { { 17, 21 }, { 21, 21 }, { 26, 26 } };
                        uint32_t vc[3]{};
                        px_ok = render_probe(qc, pc, vc, 3) &&
                                near_bgr(vc[0], 255, 0, 0) && near_bgr(vc[1], 0, 255, 0) && near_bgr(vc[2], 40, 50, 60);
                    }
                }
                tmp.tex_mirror_rtv_ = nullptr;
            }
            if (rb_tex)  rb_tex->Release();
            if (src_srv) src_srv->Release();
            if (src_tex) src_tex->Release();
            if (rt_view) rt_view->Release();
            if (rt_tex)  rt_tex->Release();
            tmp.release_gpu_vp_resources();
            tmp.dev_ = nullptr; tmp.ctx_ = nullptr;
            if (!px_ok) {
                out_fail_step = 21; out_hr = static_cast<uint32_t>(hr);
                ctx->Release(); dev->Release();
                return false;
            }
        }

        ctx->Release();
        dev->Release();
        return true;
    }

private:
    using OffIntFn  = int32_t(__fastcall*)(void*);
    using AccCtorFn = void*(__fastcall*)(void*, void*);
    using AccDtorFn = void(__fastcall*)(void*);
    using AccLockFn = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using AccMoveFn = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using AccRgbFn  = uint8_t*(__fastcall*)(void*);
    using PFN_D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
        const D3D_SHADER_MACRO* pDefines, ID3DInclude* pInclude,
        LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
        ID3DBlob** ppCode, ID3DBlob** ppErrorMsgs);

    static constexpr uint32_t kCanvasCacheSlots = 6u;
    static constexpr uint32_t kMaxGpuLines      = 16384u;

    struct GpuCanvasTexSlot {
        void*                     src_off     = nullptr;
        int32_t                   w           = 0;
        int32_t                   h           = 0;
        uint64_t                  content_gen = 0;
        uint64_t                  last_use    = 0;
        ID3D11Texture2D*          tex         = nullptr;
        ID3D11ShaderResourceView* srv         = nullptr;
        GpuCanvasTileTracker      tiles{};
    };

    struct alignas(16) CanvasVpCBData {
        float m_row0[4];       // du_dx, du_dy, u_center, 0
        float m_row1[4];       // dv_dx, dv_dy, v_center, 0
        float geom[4];         // vp_cx, vp_cy, inv_lvl0_w, inv_lvl0_h
        float geom2[4];        // lvl0_w, lvl0_h, checker_sz, all_surround
        float surround_rgb[4]; // r, g, b, use_point
        float checker_a[4];    // r, g, b, 1.0
        float checker_b[4];    // r, g, b, 1.0
        float proof[4];        // PR 2B: proof LUT grid N (0 = off), 0, 0, 0
    };

    struct alignas(16) LineVpCBData {
        float inv_w;
        float inv_h;
        float pad0;
        float pad1;
    };

    struct GpuLineVert {
        float    x;
        float    y;
        uint32_t rgba;
    };

    struct GpuTexVert {
        float    x;
        float    y;
        float    u;
        float    v;
        uint32_t rgba;
    };

    static constexpr uint32_t kMaxGpuTexts        = 64u;
    static constexpr uint32_t kTextSpriteCacheCap = 48u; // FPS readout HUD (<= 13 live + 12 templates) + guide labels

    struct GpuTextSpriteSlot {
        uint64_t                  key_hash = 0ULL;
        uint64_t                  gen      = 0ULL;
        uint64_t                  last_use = 0ULL;
        int32_t                   w        = 0;
        int32_t                   h        = 0;
        int32_t                   ox       = 0;
        int32_t                   oy       = 0;
        int32_t                   flags1   = 0;
        int32_t                   flags2   = 0;
        int32_t                   is_vert  = 0;
        bool                      has_lf   = false;
        LOGFONTW                  lf{};
        uintptr_t                 gp_font_key = 0u;
        std::wstring              text;
        std::vector<uint8_t>      bgra_pixels;
        bool                      gpu_dirty = false;
        ID3D11Texture2D*          tex       = nullptr;
        ID3D11ShaderResourceView* srv       = nullptr;
        int32_t                   tex_w     = 0;
        int32_t                   tex_h     = 0;
    };

    struct GdipRectF { float x, y, w, h; };
    struct GdipFlatApi {
        using FnCreateFmt    = int(__stdcall*)(int, unsigned short, void**);
        using FnDeleteFmt    = int(__stdcall*)(void*);
        using FnSetAlign     = int(__stdcall*)(void*, int);
        using FnSetLineAlign = int(__stdcall*)(void*, int);
        using FnSetTrim      = int(__stdcall*)(void*, int);
        using FnSetHotkey    = int(__stdcall*)(void*, int);
        using FnGetFmtFlags  = int(__stdcall*)(const void*, int*);
        using FnSetFmtFlags  = int(__stdcall*)(void*, int);
        using FnCreateBmp    = int(__stdcall*)(int, int, int, int, uint8_t*, void**);
        using FnDisposeImg   = int(__stdcall*)(void*);
        using FnGetGfx       = int(__stdcall*)(void*, void**);
        using FnDeleteGfx    = int(__stdcall*)(void*);
        using FnSetTextHint  = int(__stdcall*)(void*, int);
        using FnMeasureStr   = int(__stdcall*)(void*, const wchar_t*, int, const void*, const GdipRectF*, const void*, GdipRectF*, int*, int*);
        using FnCreateBrush  = int(__stdcall*)(uint32_t, void**);
        using FnDeleteBrush  = int(__stdcall*)(void*);
        using FnDrawStr      = int(__stdcall*)(void*, const wchar_t*, int, const void*, const GdipRectF*, const void*, const void*);

        HMODULE        mod           = nullptr;
        FnCreateFmt    create_fmt    = nullptr;
        FnDeleteFmt    delete_fmt    = nullptr;
        FnSetAlign     set_align     = nullptr;
        FnSetLineAlign set_line_align= nullptr;
        FnSetTrim      set_trim      = nullptr;
        FnSetHotkey    set_hotkey    = nullptr;
        FnGetFmtFlags  get_fmt_flags = nullptr;
        FnSetFmtFlags  set_fmt_flags = nullptr;
        FnCreateBmp    create_bmp    = nullptr;
        FnDisposeImg   dispose_img   = nullptr;
        FnGetGfx       get_gfx       = nullptr;
        FnDeleteGfx    delete_gfx    = nullptr;
        FnSetTextHint  set_text_hint = nullptr;
        FnMeasureStr   measure_str   = nullptr;
        FnCreateBrush  create_brush  = nullptr;
        FnDeleteBrush  delete_brush  = nullptr;
        FnDrawStr      draw_str      = nullptr;

        bool ensure() noexcept {
            if (draw_str) return true;
            // Only bind when host already loaded/initialized gdiplus.dll (zero static IAT dependency!).
            HMODULE m = GetModuleHandleW(L"gdiplus.dll");
            if (!m) return false;
            mod            = m;
            create_fmt     = reinterpret_cast<FnCreateFmt>(GetProcAddress(m, "GdipCreateStringFormat"));
            delete_fmt     = reinterpret_cast<FnDeleteFmt>(GetProcAddress(m, "GdipDeleteStringFormat"));
            set_align      = reinterpret_cast<FnSetAlign>(GetProcAddress(m, "GdipSetStringFormatAlign"));
            set_line_align = reinterpret_cast<FnSetLineAlign>(GetProcAddress(m, "GdipSetStringFormatLineAlign"));
            set_trim       = reinterpret_cast<FnSetTrim>(GetProcAddress(m, "GdipSetStringFormatTrimming"));
            set_hotkey     = reinterpret_cast<FnSetHotkey>(GetProcAddress(m, "GdipSetStringFormatHotkeyPrefix"));
            get_fmt_flags  = reinterpret_cast<FnGetFmtFlags>(GetProcAddress(m, "GdipGetStringFormatFlags"));
            set_fmt_flags  = reinterpret_cast<FnSetFmtFlags>(GetProcAddress(m, "GdipSetStringFormatFlags"));
            create_bmp     = reinterpret_cast<FnCreateBmp>(GetProcAddress(m, "GdipCreateBitmapFromScan0"));
            dispose_img    = reinterpret_cast<FnDisposeImg>(GetProcAddress(m, "GdipDisposeImage"));
            get_gfx        = reinterpret_cast<FnGetGfx>(GetProcAddress(m, "GdipGetImageGraphicsContext"));
            delete_gfx     = reinterpret_cast<FnDeleteGfx>(GetProcAddress(m, "GdipDeleteGraphics"));
            set_text_hint  = reinterpret_cast<FnSetTextHint>(GetProcAddress(m, "GdipSetTextRenderingHint"));
            measure_str    = reinterpret_cast<FnMeasureStr>(GetProcAddress(m, "GdipMeasureString"));
            create_brush   = reinterpret_cast<FnCreateBrush>(GetProcAddress(m, "GdipCreateSolidFill"));
            delete_brush   = reinterpret_cast<FnDeleteBrush>(GetProcAddress(m, "GdipDeleteBrush"));
            draw_str       = reinterpret_cast<FnDrawStr>(GetProcAddress(m, "GdipDrawString"));
            if (!create_fmt || !delete_fmt || !create_bmp || !dispose_img || !get_gfx ||
                !delete_gfx || !measure_str || !create_brush || !delete_brush || !draw_str) {
                draw_str = nullptr;
                return false;
            }
            return true;
        }
    };

    static bool gdiplus_measure_str_seh(
        GdipFlatApi::FnMeasureStr fn,
        void*                     gfx,
        const wchar_t*            text,
        int32_t                   text_len,
        const void*               gp_font,
        const GdipRectF*          rc,
        const void*               fmt,
        GdipRectF*                out_bbox
    ) noexcept {
        if (!fn || !gfx || !text || !gp_font || !rc || !fmt || !out_bbox) return false;
        __try {
            return fn(gfx, text, text_len, gp_font, rc, fmt, out_bbox, nullptr, nullptr) == 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool gdiplus_draw_str_seh(
        GdipFlatApi::FnDrawStr fn,
        void*                  gfx,
        const wchar_t*         text,
        int32_t                text_len,
        const void*            gp_font,
        const GdipRectF*       rc,
        const void*            fmt,
        const void*            brush
    ) noexcept {
        if (!fn || !gfx || !text || !gp_font || !rc || !fmt || !brush) return false;
        __try {
            return fn(gfx, text, text_len, gp_font, rc, fmt, brush) == 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool rasterize_text_gdiplus(
        const wchar_t* text, int32_t text_len,
        int32_t flags1, int32_t flags2, int32_t is_vert,
        void* gp_font,
        std::vector<uint8_t>& out_bgra,
        int32_t& out_w, int32_t& out_h, int32_t& out_ox, int32_t& out_oy
    ) noexcept {
        static GdipFlatApi api{};
        if (!gp_font || !api.ensure()) return false;

        void* fmt = nullptr;
        if (api.create_fmt(0, 0, &fmt) != 0 || !fmt) return false;

        // Exact mirror of CSP 0x1B88F20 StringFormat configuration
        if (flags1 != 0) {
            if (api.set_align) {
                const int halign = ((flags1 & 3) == 3) ? 2 : (((flags1 & 3) == 2) ? 1 : 0);
                api.set_align(fmt, halign);
            }
            if (api.set_line_align) {
                const int valign = ((flags1 & 0xC) == 0xC) ? 2 : (((flags1 & 0xC) == 8) ? 1 : 0);
                api.set_line_align(fmt, valign);
            }
        }
        if (flags2 != 0) {
            if ((flags2 & 1) && api.set_trim) {
                const int trim = (flags2 & 2) ? 5 : ((flags2 & 4) ? 4 : 3);
                api.set_trim(fmt, trim);
            }
            if (api.set_hotkey) {
                if (flags2 & 8)         api.set_hotkey(fmt, 1);
                else if (flags2 & 0x10) api.set_hotkey(fmt, 2);
            }
        }
        if (api.get_fmt_flags && api.set_fmt_flags) {
            int sf = 0;
            api.get_fmt_flags(fmt, &sf);
            if (is_vert != 0) sf |= 2;       // StringFormatFlagsDirectionVertical
            sf |= 0x1000;                     // StringFormatFlagsNoWrap
            api.set_fmt_flags(fmt, sf);
        }

        // Measure on 1x1 dummy ARGB32 bitmap at layout (0, 0, 0, 0)
        uint32_t dummy_px = 0u;
        void* m_bmp = nullptr;
        void* m_gfx = nullptr;
        GdipRectF bbox{};
        bool measured = false;
        if (api.create_bmp(1, 1, 4, 0x26200A, reinterpret_cast<uint8_t*>(&dummy_px), &m_bmp) == 0 && m_bmp) {
            if (api.get_gfx(m_bmp, &m_gfx) == 0 && m_gfx) {
                const GdipRectF zero_rc{ 0.0f, 0.0f, 0.0f, 0.0f };
                measured = gdiplus_measure_str_seh(api.measure_str, m_gfx, text, text_len, gp_font, &zero_rc, fmt, &bbox);
                api.delete_gfx(m_gfx);
            }
            api.dispose_img(m_bmp);
        }
        if (!measured || bbox.w <= 0.0f || bbox.h <= 0.0f) {
            api.delete_fmt(fmt);
            return false;
        }

        const int32_t ox = static_cast<int32_t>(std::floor(bbox.x));
        const int32_t oy = static_cast<int32_t>(std::floor(bbox.y));
        const int32_t w  = static_cast<int32_t>(std::ceil(bbox.x + bbox.w)) - ox + 2;
        const int32_t h  = static_cast<int32_t>(std::ceil(bbox.y + bbox.h)) - oy + 2;
        if (w <= 0 || h <= 0 || w > 1024 || h > 256) {
            api.delete_fmt(fmt);
            return false;
        }

        try {
            out_bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
        } catch (...) {
            api.delete_fmt(fmt);
            return false;
        }
        void* bmp = nullptr;
        void* gfx = nullptr;
        void* brush = nullptr;
        bool ok = false;
        if (api.create_bmp(w, h, w * 4, 0x26200A, out_bgra.data(), &bmp) == 0 && bmp) {
            if (api.get_gfx(bmp, &gfx) == 0 && gfx) {
                if (api.set_text_hint) api.set_text_hint(gfx, 4); // TextRenderingHintAntiAlias (clean alpha on ARGB32)
                if (api.create_brush(0xFFFFFFFFu, &brush) == 0 && brush) {
                    const GdipRectF draw_rc{ static_cast<float>(-ox), static_cast<float>(-oy), 0.0f, 0.0f };
                    ok = gdiplus_draw_str_seh(api.draw_str, gfx, text, text_len, gp_font, &draw_rc, fmt, brush);
                    api.delete_brush(brush);
                }
                api.delete_gfx(gfx);
            }
            api.dispose_img(bmp);
        }
        api.delete_fmt(fmt);
        if (!ok) {
            out_bgra.clear();
            return false;
        }
        out_w = w; out_h = h; out_ox = ox; out_oy = oy;
        return true;
    }

    static bool rasterize_text_gdi(
        const wchar_t* text, int32_t text_len,
        int32_t flags1,
        HFONT hfont,
        std::vector<uint8_t>& out_bgra,
        int32_t& out_w, int32_t& out_h, int32_t& out_ox, int32_t& out_oy
    ) noexcept {
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        HFONT use_font = hfont ? hfont : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HGDIOBJ old_font = SelectObject(dc, use_font);

        RECT mrc{ 0, 0, 0, 0 };
        DrawTextW(dc, text, text_len, &mrc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        const int32_t w = (mrc.right - mrc.left) + 2;
        const int32_t h = (mrc.bottom - mrc.top) + 2;
        if (w <= 0 || h <= 0 || w > 1024 || h > 256) {
            SelectObject(dc, old_font);
            DeleteDC(dc);
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = w;
        bmi.bmiHeader.biHeight      = -h; // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0u);
        if (!dib || !bits) {
            if (dib) DeleteObject(dib);
            SelectObject(dc, old_font);
            DeleteDC(dc);
            return false;
        }
        HGDIOBJ old_bmp = SelectObject(dc, dib);
        std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT drc{ 1, 1, w, h };
        DrawTextW(dc, text, text_len, &drc, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();

        try {
            out_bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        } catch (...) {
            SelectObject(dc, old_bmp);
            SelectObject(dc, old_font);
            DeleteObject(dib);
            DeleteDC(dc);
            return false;
        }
        const auto* src = reinterpret_cast<const uint8_t*>(bits);
        for (size_t i = 0u, n = static_cast<size_t>(w) * static_cast<size_t>(h); i < n; ++i) {
            const uint32_t b = src[i * 4u + 0u];
            const uint32_t g = src[i * 4u + 1u];
            const uint32_t r = src[i * 4u + 2u];
            const uint8_t cov = static_cast<uint8_t>((r * 77u + g * 150u + b * 29u + 128u) >> 8);
            out_bgra[i * 4u + 0u] = 255u;
            out_bgra[i * 4u + 1u] = 255u;
            out_bgra[i * 4u + 2u] = 255u;
            out_bgra[i * 4u + 3u] = cov;
        }

        SelectObject(dc, old_bmp);
        SelectObject(dc, old_font);
        DeleteObject(dib);
        DeleteDC(dc);

        const int32_t ox = ((flags1 & 3) == 3) ? -(w - 2) : (((flags1 & 3) == 2) ? -((w - 2) / 2) : 0);
        const int32_t oy = ((flags1 & 0xC) == 0xC) ? -(h - 2) : (((flags1 & 0xC) == 8) ? -((h - 2) / 2) : 0);
        out_w = w; out_h = h; out_ox = ox - 1; out_oy = oy - 1;
        return true;
    }

    bool ensure_text_sprite_gpu(GpuTextSpriteSlot& sl) noexcept {
        if (!dev_ || !ctx_ || sl.w <= 0 || sl.h <= 0 ||
            sl.bgra_pixels.size() < static_cast<size_t>(sl.w) * static_cast<size_t>(sl.h) * 4u) {
            return false;
        }
        if (sl.tex && sl.srv && !sl.gpu_dirty && sl.tex_w == sl.w && sl.tex_h == sl.h) {
            return true;
        }
        if (!sl.tex || sl.tex_w != sl.w || sl.tex_h != sl.h) {
            if (sl.srv) { sl.srv->Release(); sl.srv = nullptr; }
            if (sl.tex) { sl.tex->Release(); sl.tex = nullptr; }
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = static_cast<UINT>(sl.w);
            td.Height           = static_cast<UINT>(sl.h);
            td.MipLevels        = 1u;
            td.ArraySize        = 1u;
            td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1u;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem     = sl.bgra_pixels.data();
            init.SysMemPitch = static_cast<UINT>(sl.w) * 4u;
            const HRESULT hr_tex = dev_->CreateTexture2D(&td, &init, &sl.tex);
            if (FAILED(hr_tex) || !sl.tex) {
                handle_device_lost_hr(hr_tex);
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format                    = DXGI_FORMAT_B8G8R8A8_UNORM;
            srvd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MostDetailedMip = 0u;
            srvd.Texture2D.MipLevels       = 1u;
            const HRESULT hr_srv = dev_->CreateShaderResourceView(sl.tex, &srvd, &sl.srv);
            if (FAILED(hr_srv) || !sl.srv) {
                sl.tex->Release(); sl.tex = nullptr;
                handle_device_lost_hr(hr_srv);
                return false;
            }
            sl.tex_w = sl.w;
            sl.tex_h = sl.h;
            sl.gpu_dirty = false;
            return true;
        }
        ctx_->UpdateSubresource(sl.tex, 0u, nullptr, sl.bgra_pixels.data(), static_cast<UINT>(sl.w) * 4u, 0u);
        sl.gpu_dirty = false;
        return true;
    }

    void release_gpu_vp_resources() noexcept {
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            if (canvas_slots_[i].srv) { canvas_slots_[i].srv->Release(); canvas_slots_[i].srv = nullptr; }
            if (canvas_slots_[i].tex) { canvas_slots_[i].tex->Release(); canvas_slots_[i].tex = nullptr; }
            canvas_slots_[i].src_off = nullptr;
            canvas_slots_[i].w = 0; canvas_slots_[i].h = 0;
            canvas_slots_[i].content_gen = 0;
            canvas_slots_[i].tiles.clear_all();
        }
        for (uint32_t i = 0u; i < kTextSpriteCacheCap; ++i) {
            if (text_sprites_[i].srv) { text_sprites_[i].srv->Release(); text_sprites_[i].srv = nullptr; }
            if (text_sprites_[i].tex) { text_sprites_[i].tex->Release(); text_sprites_[i].tex = nullptr; }
            text_sprites_[i].tex_w = 0;
            text_sprites_[i].tex_h = 0;
            text_sprites_[i].gpu_dirty = !text_sprites_[i].bgra_pixels.empty();
        }
        if (vp_vs_)            { vp_vs_->Release();            vp_vs_            = nullptr; }
        if (vp_ps_)            { vp_ps_->Release();            vp_ps_            = nullptr; }
        if (vp_proof_ps_)      { vp_proof_ps_->Release();      vp_proof_ps_      = nullptr; }
        if (vp_cb_)            { vp_cb_->Release();            vp_cb_            = nullptr; }
        if (sam_trilinear_)    { sam_trilinear_->Release();    sam_trilinear_    = nullptr; }
        if (sam_point_)        { sam_point_->Release();        sam_point_        = nullptr; }
        if (line_vs_)          { line_vs_->Release();          line_vs_          = nullptr; }
        if (line_ps_)          { line_ps_->Release();          line_ps_          = nullptr; }
        if (line_il_)          { line_il_->Release();          line_il_          = nullptr; }
        if (line_cb_)          { line_cb_->Release();          line_cb_          = nullptr; }
        if (line_vb_)          { line_vb_->Release();          line_vb_          = nullptr; }
        if (overlay_tex_vs_)   { overlay_tex_vs_->Release();   overlay_tex_vs_   = nullptr; }
        if (overlay_tex_ps_)   { overlay_tex_ps_->Release();   overlay_tex_ps_   = nullptr; }
        if (overlay_tex_il_)   { overlay_tex_il_->Release();   overlay_tex_il_   = nullptr; }
        if (overlay_tex_vb_)   { overlay_tex_vb_->Release();   overlay_tex_vb_   = nullptr; }
        if (rs_scissor_)        { rs_scissor_->Release();        rs_scissor_        = nullptr; }
        if (bs_alpha_)          { bs_alpha_->Release();          bs_alpha_          = nullptr; }
        if (bs_opaque_)         { bs_opaque_->Release();         bs_opaque_         = nullptr; }
        if (first_mount_query_) { first_mount_query_->Release(); first_mount_query_ = nullptr; }
        recorded_lines_.clear();
        recorded_rects_.clear();
        recorded_texts_.clear();
        line_verts_scratch_.clear();
    }

    bool init_gpu_vp_shaders() noexcept {
        if (!dev_) return false;
        if (vp_vs_ && vp_ps_ && line_vs_ && line_ps_) return true;

        // Precompiled build-time SM 5.0 DXBC (gp_shaders_dxbc.hpp): zero LoadLibrary("d3dcompiler_47.dll")
        // and zero synchronous runtime D3DCompile() stalls on cold open or after idle reclaim!
        bool ok =
            SUCCEEDED(dev_->CreateVertexShader(csp_turbo::gp::dxbc::kVpVS, sizeof(csp_turbo::gp::dxbc::kVpVS), nullptr, &vp_vs_)) &&
            SUCCEEDED(dev_->CreatePixelShader(csp_turbo::gp::dxbc::kVpPS, sizeof(csp_turbo::gp::dxbc::kVpPS), nullptr, &vp_ps_)) &&
            SUCCEEDED(dev_->CreateVertexShader(csp_turbo::gp::dxbc::kLineVS, sizeof(csp_turbo::gp::dxbc::kLineVS), nullptr, &line_vs_)) &&
            SUCCEEDED(dev_->CreatePixelShader(csp_turbo::gp::dxbc::kLinePS, sizeof(csp_turbo::gp::dxbc::kLinePS), nullptr, &line_ps_));
        if (ok) {
            D3D11_INPUT_ELEMENT_DESC ied[2]{};
            ied[0] = { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
            ied[1] = { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 };
            ok = SUCCEEDED(dev_->CreateInputLayout(
                ied, 2u, csp_turbo::gp::dxbc::kLineVS, sizeof(csp_turbo::gp::dxbc::kLineVS), &line_il_));
        }
        if (ok && !overlay_tex_vs_) {
            const bool tok =
                SUCCEEDED(dev_->CreateVertexShader(csp_turbo::gp::dxbc::kOverlayTexVS, sizeof(csp_turbo::gp::dxbc::kOverlayTexVS), nullptr, &overlay_tex_vs_)) &&
                SUCCEEDED(dev_->CreatePixelShader(csp_turbo::gp::dxbc::kOverlayTexPS, sizeof(csp_turbo::gp::dxbc::kOverlayTexPS), nullptr, &overlay_tex_ps_));
            if (tok) {
                D3D11_INPUT_ELEMENT_DESC tied[3]{};
                tied[0] = { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
                tied[1] = { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0,  8, D3D11_INPUT_PER_VERTEX_DATA, 0 };
                tied[2] = { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 };
                D3D11_BUFFER_DESC tvbd{};
                tvbd.ByteWidth      = 6u * sizeof(GpuTexVert);
                tvbd.Usage          = D3D11_USAGE_DYNAMIC;
                tvbd.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
                tvbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(dev_->CreateInputLayout(
                        tied, 3u, csp_turbo::gp::dxbc::kOverlayTexVS, sizeof(csp_turbo::gp::dxbc::kOverlayTexVS), &overlay_tex_il_)) ||
                    FAILED(dev_->CreateBuffer(&tvbd, nullptr, &overlay_tex_vb_))) {
                    if (overlay_tex_vs_) { overlay_tex_vs_->Release(); overlay_tex_vs_ = nullptr; }
                    if (overlay_tex_ps_) { overlay_tex_ps_->Release(); overlay_tex_ps_ = nullptr; }
                    if (overlay_tex_il_) { overlay_tex_il_->Release(); overlay_tex_il_ = nullptr; }
                    if (overlay_tex_vb_) { overlay_tex_vb_->Release(); overlay_tex_vb_ = nullptr; }
                }
            }
        }
        if (ok && !vp_proof_ps_) {
            // PR 2B: precompiled (build-time, WARNINGS_ARE_ERRORS) proof variant of vp_ps_. Optional: when it
            // cannot be created, proof_ps_ready() stays false and E82 keeps proofed views on Stock.
            if (FAILED(dev_->CreatePixelShader(csp_turbo::gp::dxbc::kVpProofPS, sizeof(csp_turbo::gp::dxbc::kVpProofPS),
                                               nullptr, &vp_proof_ps_))) {
                vp_proof_ps_ = nullptr;
            }
        }

        if (ok) {
            D3D11_BUFFER_DESC cbd{};
            cbd.ByteWidth      = sizeof(CanvasVpCBData);
            cbd.Usage          = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ok = SUCCEEDED(dev_->CreateBuffer(&cbd, nullptr, &vp_cb_));
            cbd.ByteWidth = sizeof(LineVpCBData);
            if (ok) ok = SUCCEEDED(dev_->CreateBuffer(&cbd, nullptr, &line_cb_));

            D3D11_BUFFER_DESC vbd{};
            vbd.ByteWidth      = kMaxGpuLines * 6u * sizeof(GpuLineVert);
            vbd.Usage          = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (ok) ok = SUCCEEDED(dev_->CreateBuffer(&vbd, nullptr, &line_vb_));

            D3D11_SAMPLER_DESC sd{};
            sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD         = D3D11_FLOAT32_MAX;
            if (ok) ok = SUCCEEDED(dev_->CreateSamplerState(&sd, &sam_trilinear_));
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            if (ok) ok = SUCCEEDED(dev_->CreateSamplerState(&sd, &sam_point_));

            D3D11_RASTERIZER_DESC rsd{};
            rsd.FillMode        = D3D11_FILL_SOLID;
            rsd.CullMode        = D3D11_CULL_NONE;
            rsd.DepthClipEnable = TRUE;
            rsd.ScissorEnable   = TRUE;
            if (ok) ok = SUCCEEDED(dev_->CreateRasterizerState(&rsd, &rs_scissor_));

            D3D11_BLEND_DESC bsd{};
            bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            if (ok) ok = SUCCEEDED(dev_->CreateBlendState(&bsd, &bs_opaque_));
            bsd.RenderTarget[0].BlendEnable    = TRUE;
            bsd.RenderTarget[0].SrcBlend       = D3D11_BLEND_SRC_ALPHA;
            bsd.RenderTarget[0].DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
            bsd.RenderTarget[0].BlendOp        = D3D11_BLEND_OP_ADD;
            bsd.RenderTarget[0].SrcBlendAlpha  = D3D11_BLEND_ONE;
            bsd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            bsd.RenderTarget[0].BlendOpAlpha   = D3D11_BLEND_OP_ADD;
            if (ok) ok = SUCCEEDED(dev_->CreateBlendState(&bsd, &bs_alpha_));
        }
        if (!ok) release_gpu_vp_resources();
        return ok;
    }

    // One-shot diagnostic readback of live tex_mirror_ when triggered by csp_dump_gpu_vp.txt
    void maybe_dump_live_gpu_vp_bmp() noexcept {
        // Check trigger file at most once per 16ms (single fast GetFileAttributesW only during GPU VP!)
        const uint64_t now = GetTickCount64();
        if (now < last_dump_check_ms_ + 16ULL) return;
        last_dump_check_ms_ = now;
        const wchar_t* const kTrig = paths::gpu_dump_trig_path();
        if (GetFileAttributesW(kTrig) == INVALID_FILE_ATTRIBUTES) return;
        char out_path[512]{};
        {
            FILE* tf = nullptr;
            if (_wfopen_s(&tf, kTrig, L"rb") != 0 || !tf) return;
            const size_t n = std::fread(out_path, 1, sizeof(out_path) - 1, tf);
            std::fclose(tf);
            out_path[n] = '\0';
            while (n > 0 && (out_path[std::strlen(out_path) - 1] == '\r' ||
                             out_path[std::strlen(out_path) - 1] == '\n' ||
                             out_path[std::strlen(out_path) - 1] == ' ')) {
                out_path[std::strlen(out_path) - 1] = '\0';
            }
        }
        DeleteFileW(kTrig);
        if (!out_path[0] || !dev_ || !ctx_ || !tex_mirror_ || swap_w_ <= 0 || swap_h_ <= 0) return;

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = static_cast<UINT>(swap_w_); sd.Height = static_cast<UINT>(swap_h_);
        sd.MipLevels = 1u; sd.ArraySize = 1u;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1u;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* rb = nullptr;
        if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &rb)) || !rb) return;
        ctx_->CopyResource(rb, tex_mirror_);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx_->Map(rb, 0u, D3D11_MAP_READ, 0u, &m)) && m.pData) {
            const int32_t w = swap_w_, h = swap_h_;
            const uint32_t row_bytes = static_cast<uint32_t>(((w * 3) + 3) & ~3);
            const uint32_t img_bytes = row_bytes * static_cast<uint32_t>(h);
            BITMAPFILEHEADER bfh{};
            bfh.bfType = 0x4D42u;
            bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            bfh.bfSize = bfh.bfOffBits + img_bytes;
            BITMAPINFOHEADER bih{};
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = w; bih.biHeight = -h; // top-down
            bih.biPlanes = 1; bih.biBitCount = 24; bih.biSizeImage = img_bytes;
            FILE* f = nullptr;
            if (fopen_s(&f, out_path, "wb") == 0 && f) {
                std::fwrite(&bfh, 1, sizeof(bfh), f);
                std::fwrite(&bih, 1, sizeof(bih), f);
                std::vector<uint8_t> row(row_bytes, 0);
                for (int32_t y = 0; y < h; ++y) {
                    const auto* src = reinterpret_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                    for (int32_t x = 0; x < w; ++x) {
                        row[x * 3 + 0] = src[x * 4 + 0];
                        row[x * 3 + 1] = src[x * 4 + 1];
                        row[x * 3 + 2] = src[x * 4 + 2];
                    }
                    std::fwrite(row.data(), 1, row_bytes, f);
                }
                std::fclose(f);
            }
            ctx_->Unmap(rb, 0u);
        }
        rb->Release();
    }

    bool upload_strip_inline(void* offscreen, const D3D11FlipRect& st_rc, int32_t tile_w, int32_t tile_h) noexcept {
        if (st_rc.empty()) return true;
        const int32_t sw = st_rc.width();
        const int32_t sh = st_rc.height();

        // Fast zero-stall path: D3D11_USAGE_DYNAMIC + D3D11_MAP_WRITE_DISCARD strip texture!
        // Driver renames backing memory in ~2us (zero GPU sync stall, zero GDI_COMPATIBLE flush!).
        ID3D11Texture2D* stage_tex = nullptr;
        D3D11_MAP map_type = D3D11_MAP_WRITE_DISCARD;
        if (strip_h_tex_ && sw <= swap_w_ && sh <= kStripBandMax) {
            stage_tex = strip_h_tex_;
        } else if (strip_v_tex_ && sw <= kStripBandMax && sh <= swap_h_) {
            stage_tex = strip_v_tex_;
        } else {
            const uint32_t slot = stage_slot_;
            stage_slot_ = (stage_slot_ + 1u) % kStagingCount;
            stage_tex = upload_tex_[slot];
            map_type = D3D11_MAP_WRITE;
        }
        if (!stage_tex) return false;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr_map = ctx_->Map(stage_tex, 0u, map_type, 0u, &mapped);
        if (FAILED(hr_map) || !mapped.pData) {
            if (SUCCEEDED(hr_map)) ctx_->Unmap(stage_tex, 0u);
            handle_device_lost_hr(hr_map);
            return false;
        }
        const int32_t dst_stride_px = static_cast<int32_t>(mapped.RowPitch >> 2);
        uint32_t* dst_bits = reinterpret_cast<uint32_t*>(mapped.pData);

        const int32_t lock_rc[4] = { st_rc.x0, st_rc.y0, st_rc.x1, st_rc.y1 };
        alignas(16) uint8_t acc[0x180]{};
        fn_acc_ctor_(acc, offscreen);
        if (fn_acc_lock_(acc, 0, lock_rc) == 0) {
            fn_acc_dtor_(acc);
            ctx_->Unmap(stage_tex, 0u);
            return false;
        }
        const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
        const int32_t tx0 = st_rc.x0 / tile_w, tx1 = (st_rc.x1 - 1) / tile_w;
        const int32_t ty0 = st_rc.y0 / tile_h, ty1 = (st_rc.y1 - 1) / tile_h;
        bool ok = true;
        for (int32_t ty = ty0; ty <= ty1 && ok; ++ty) {
            const int32_t iy0 = std::max(ty * tile_h, st_rc.y0);
            const int32_t iy1 = std::min((ty + 1) * tile_h, st_rc.y1);
            const int32_t rh  = iy1 - iy0;
            if (rh <= 0) continue;
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t ix0 = std::max(tx * tile_w, st_rc.x0);
                const int32_t ix1 = std::min((tx + 1) * tile_w, st_rc.x1);
                const int32_t rw  = ix1 - ix0;
                if (rw <= 0) continue;
                if (fn_acc_move_(acc, ix0, iy0) == 0) { ok = false; break; }
                const uint8_t* rgb = fn_acc_rgb_(acc);
                if (!rgb || cur->rgb_bpp != 4 || cur->rgb_stride < rw * 4) { ok = false; break; }
                uint32_t* dst = dst_bits + static_cast<int64_t>(iy0 - st_rc.y0) * dst_stride_px + (ix0 - st_rc.x0);
                copy_bgrx_tile_rows_avx2(rgb, cur->rgb_stride, dst, dst_stride_px, rw, rh, false);
            }
        }
        fn_acc_dtor_(acc);
        ctx_->Unmap(stage_tex, 0u);
        if (!ok) return false;

        D3D11_BOX src_box{ 0u, 0u, 0u, static_cast<UINT>(sw), static_cast<UINT>(sh), 1u };
        ctx_->CopySubresourceRegion(
            tex_mirror_, 0u, static_cast<UINT>(st_rc.x0), static_cast<UINT>(st_rc.y0), 0u,
            stage_tex, 0u, &src_box);
        return true;
    }

public:
    // vp_ps_ constant buffer from the unified ViewMap. `vp_c*_win` = scissor center in window (client)
    // pixels, `vp_c*` = the same center in render-target pixels. Pure: unit-tested for DPI / window
    // origin parity against ViewMap::client_to_canvas.
    static CanvasVpCBData build_vp_cb(
        const GpuViewportFrameParams& p, double vp_cx_win, double vp_cy_win, double vp_cx, double vp_cy
    ) noexcept {
        const ViewMap vm = ViewMap::from(p);
        double u_c = 0.0, v_c = 0.0;
        vm.client_to_canvas(vp_cx_win, vp_cy_win, u_c, v_c);
        CanvasVpCBData cb{};
        cb.m_row0[0]       = static_cast<float>(vm.du_dx());
        cb.m_row0[1]       = static_cast<float>(vm.du_dy());
        cb.m_row0[2]       = static_cast<float>(u_c);
        cb.m_row0[3]       = static_cast<float>(vm.tex_org_x);
        cb.m_row1[0]       = static_cast<float>(vm.dv_dx());
        cb.m_row1[1]       = static_cast<float>(vm.dv_dy());
        cb.m_row1[2]       = static_cast<float>(v_c);
        cb.m_row1[3]       = static_cast<float>(vm.tex_org_y);
        cb.geom[0]         = static_cast<float>(vp_cx);
        cb.geom[1]         = static_cast<float>(vp_cy);
        cb.geom[2]         = (vm.tex_w > 0) ? (1.0f / static_cast<float>(vm.tex_w)) : 0.0f;
        cb.geom[3]         = (vm.tex_h > 0) ? (1.0f / static_cast<float>(vm.tex_h)) : 0.0f;
        cb.geom2[0]        = static_cast<float>(vm.canvas_w);
        cb.geom2[1]        = static_cast<float>(vm.canvas_h);
        cb.geom2[2]        = static_cast<float>(p.checker_sz > 0 ? p.checker_sz : 8);
        cb.geom2[3]        = p.all_surround ? 1.0f : 0.0f;
        cb.surround_rgb[0] = static_cast<float>(p.surround_rgb[0]) * (1.0f / 255.0f);
        cb.surround_rgb[1] = static_cast<float>(p.surround_rgb[1]) * (1.0f / 255.0f);
        cb.surround_rgb[2] = static_cast<float>(p.surround_rgb[2]) * (1.0f / 255.0f);
        // Nearest-neighbor pixel-crisp sampling only when unrotated, composite LOD is at least view mip
        // (ms >= 1.0, so coarser Scrub preview LOD 1 uses smooth bilinear instead of 2x2 blocks),
        // AND >= 2 client px per canvas px.
        const bool is_unrotated = (std::fabs(vm.du_dy()) < 1e-6 && std::fabs(vm.dv_dx()) < 1e-6);
        cb.surround_rgb[3] = (is_unrotated && vm.ms >= 1.0 && (p.zoom_scale / vm.dpi) >= 2.0) ? 1.0f : 0.0f;
        cb.checker_a[0]    = static_cast<float>(p.checker_a_rgb[0]) * (1.0f / 255.0f);
        cb.checker_a[1]    = static_cast<float>(p.checker_a_rgb[1]) * (1.0f / 255.0f);
        cb.checker_a[2]    = static_cast<float>(p.checker_a_rgb[2]) * (1.0f / 255.0f);
        // Bug D: D3D11 linear texel-center / AreaBox midpoint bias for g_sam_tri when half_px_center == 0.
        const double step_px = vm.texels_per_px();
        const double lin_bias = (p.half_px_center != 0)
            ? 0.0
            : std::max(0.5 * vm.ms, 0.5 * step_px);
        cb.checker_a[3]    = static_cast<float>(lin_bias);
        cb.checker_b[0]    = static_cast<float>(p.checker_b_rgb[0]) * (1.0f / 255.0f);
        cb.checker_b[1]    = static_cast<float>(p.checker_b_rgb[1]) * (1.0f / 255.0f);
        cb.checker_b[2]    = static_cast<float>(p.checker_b_rgb[2]) * (1.0f / 255.0f);
        cb.checker_b[3]    = p.blank_white ? 2.0f : 1.0f;
        cb.proof[0]        = (p.proof_lut_srv != nullptr && p.proof_lut_n >= 2u) ? static_cast<float>(p.proof_lut_n) : 0.0f;
        // Exact CSP E70/E70b separable Area-Box parameters:
        //   proof[1] = box width F in composite-LOD texels (keep >= 1.0 when ms < 1.0 so Scrub LOD 1 stays smooth)
        //   proof[2] = box origin offset (-0.5*F when half_px_center!=0, 0.0 when half_px_center==0)
        const double eff_f = (vm.ms < 1.0) ? std::max(step_px, 1.0) : std::max(step_px, 1e-4);
        cb.proof[1]        = static_cast<float>(eff_f);
        cb.proof[2]        = (p.half_px_center != 0) ? static_cast<float>(-0.5 * eff_f) : 0.0f;
        const int32_t csz_i  = (p.checker_sz > 0) ? p.checker_sz : 8;
        const int32_t period = csz_i * 2;
        const int32_t off_x  = static_cast<int32_t>(std::llround(vp_cx_win - vp_cx));
        const int32_t off_y  = static_cast<int32_t>(std::llround(vp_cy_win - vp_cy));
        auto pos_mod = [period](int32_t v) noexcept -> uint32_t {
            const int32_t r = v % period;
            return static_cast<uint32_t>((r < 0) ? (r + period) : r) & 4095u;
        };
        cb.proof[3]        = static_cast<float>(pos_mod(off_x) | (pos_mod(off_y) << 12u));
        return cb;
    }

    // Live bytes of the presenter's D3D11 surfaces (mirror, flip swapchain, GDI staging, strips, GPU
    // viewport cache slots), reported into Engine 82's VramLedger on every session arm (I-VRAM-ORDER).
    static constexpr uint64_t estimate_vram_bytes(
        int32_t swap_w, int32_t swap_h, uint32_t swap_buffers, bool has_mirror,
        uint32_t staging_count, bool has_strips, int32_t strip_band, uint64_t canvas_slot_bytes
    ) noexcept {
        if (swap_w <= 0 || swap_h <= 0) return canvas_slot_bytes;
        const uint64_t frame = static_cast<uint64_t>(swap_w) * static_cast<uint64_t>(swap_h) * 4ULL;
        uint64_t total = frame * swap_buffers + (has_mirror ? frame : 0ULL) + frame * staging_count;
        if (has_strips) {
            const uint64_t band_h = static_cast<uint64_t>(std::min<int32_t>(swap_h, strip_band));
            const uint64_t band_w = static_cast<uint64_t>(std::min<int32_t>(swap_w, strip_band));
            total += static_cast<uint64_t>(swap_w) * band_h * 4ULL + band_w * static_cast<uint64_t>(swap_h) * 4ULL;
        }
        return total + canvas_slot_bytes;
    }

    uint64_t vram_bytes_estimate() const noexcept {
        uint64_t slots = 0ULL;
        for (uint32_t i = 0; i < kCanvasCacheSlots; ++i) {
            if (canvas_slots_[i].tex && canvas_slots_[i].w > 0 && canvas_slots_[i].h > 0) {
                slots += static_cast<uint64_t>(canvas_slots_[i].w) * static_cast<uint64_t>(canvas_slots_[i].h) * 4ULL;
            }
        }
        uint32_t staging = 0u;
        for (uint32_t i = 0; i < kStagingCount; ++i) staging += upload_tex_[i] ? 1u : 0u;
        return estimate_vram_bytes(swap_w_, swap_h_, swap_chain_ ? 3u : 0u, tex_mirror_ != nullptr,
                                   staging, strip_h_tex_ != nullptr || strip_v_tex_ != nullptr, kStripBandMax, slots) +
               estimate_vram_bytes(warm_pl_w_, warm_pl_h_, warm_pl_sc_ ? 3u : 0u, warm_pl_mirror_ != nullptr,
                                   0u, false, kStripBandMax, 0ULL) +
               external_layer_vram_.load(std::memory_order_relaxed);
    }

    // Headless unit-test seam: exercises the real D3D11 GPU viewport + overlay rect/line/text pipeline
    // into an offscreen BGRA8 texture (zero HWND, zero DComp, zero visible window) and reads back pixels.
    // Test seam: the post-merge overlay line geometry render_gpu_viewport_to_mirror would draw (no device needed).
    std::vector<GpuOverlayLineGeom> debug_resolved_overlay_lines(
        const GpuViewportFrameParams& p, int32_t off_x = 0, int32_t off_y = 0
    ) noexcept {
        resolve_overlay_lines_for_render(p, off_x, off_y);
        std::vector<GpuOverlayLineGeom> out;
        for (const auto& rl : ov_resolved_scratch_) {
            if (!rl.skip) out.push_back(rl.g);
        }
        return out;
    }
    uint64_t gpu_vp_line_merges_count() const noexcept { return gpu_vp_line_merges_.load(std::memory_order_relaxed); }

    bool debug_render_gpu_vp_overlays_to_bgra(
        const GpuViewportFrameParams& p,
        const D3D11FlipRect&          scope_rc,
        std::vector<uint32_t>&        out_bgra
    ) noexcept {
        const int32_t w = scope_rc.width();
        const int32_t h = scope_rc.height();
        if (w <= 0 || h <= 0 || !ensure_device() || !init_gpu_vp_shaders()) return false;
        if (!create_size_resources(w, h, false) || !has_gpu_vp_ready()) return false;
        const D3D11FlipRect prev_scope = scope_rc_;
        scope_rc_ = scope_rc;
        render_gpu_viewport_to_mirror(p, p.external_canvas_srv, scope_rc);
        scope_rc_ = prev_scope;

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = static_cast<UINT>(w); sd.Height = static_cast<UINT>(h);
        sd.MipLevels = 1u; sd.ArraySize = 1u;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1u;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* rb = nullptr;
        if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &rb)) || !rb) {
            release_size_resources();
            return false;
        }
        ctx_->CopyResource(rb, tex_mirror_);
        D3D11_MAPPED_SUBRESOURCE m{};
        bool ok = false;
        if (SUCCEEDED(ctx_->Map(rb, 0u, D3D11_MAP_READ, 0u, &m)) && m.pData) {
            out_bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
            for (int32_t y = 0; y < h; ++y) {
                std::memcpy(out_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
                            reinterpret_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                            static_cast<size_t>(w) * 4u);
            }
            ctx_->Unmap(rb, 0u);
            ok = true;
        }
        rb->Release();
        release_size_resources();
        return ok;
    }

    // Engine 83 PR 2 (audit P1-16): VRAM other CompositionHost layers hold on the shared device (the GPU Timeline's
    // swapchain + Body / Ruler / Under / Compose). Counted as "ours" in Engine 82's ledger, never as CSP commit.
    void set_external_layer_vram_bytes(uint64_t bytes) noexcept {
        external_layer_vram_.store(bytes, std::memory_order_relaxed);
    }
    uint64_t external_layer_vram_bytes() const noexcept { return external_layer_vram_.load(std::memory_order_relaxed); }

    // Headless test seam: borrow/unborrow a WARP D3D11 device without owning it.
    void debug_borrow_device(ID3D11Device* d, ID3D11DeviceContext* c) noexcept {
        dev_ = d;
        ctx_ = c;
    }
    void debug_fail_next_viewport_map_for_test(HRESULT hr) noexcept { debug_vp_map_hr_ = hr; }
    void debug_unborrow_device() noexcept {
        release_size_resources();
        release_gpu_vp_resources();
        dev_ = nullptr;
        ctx_ = nullptr;
    }

private:
    struct ResolvedOverlayLine {
        GpuOverlayLineGeom g{};
        uint32_t rgba      = 0u;
        void*    target_off = nullptr;
        uint32_t pass      = 0u;
        bool     mergeable = false;
        bool     skip      = false;
    };

    // Resolve every recorded line to exact pixel geometry (slot offset / opacity applied), then union collinear
    // overlapping axis-aligned spans that share one composite pass (same target slot or commit pass, color,
    // thickness rows): CSP rasterizes them opaque onto one scratch overlay and composites ONCE, so a pixel
    // covered by outer / bleed / inner frame borders must blend exactly once. Lines CSP draws straight onto
    // window_off (commit_pass 0) blend per draw in CSP too and are never merged. The union is emitted at its
    // earliest member's draw position, preserving painter's order against other colors.
    void resolve_overlay_lines_for_render(const GpuViewportFrameParams& p, int32_t off_x, int32_t off_y) noexcept {
        ov_resolved_scratch_.clear();
        ov_merge_order_scratch_.clear();
        for (const auto& ln : recorded_lines_) {
            int32_t ox = 0, oy = 0;
            uint32_t line_rgba = ln.rgba;
            if (ln.target_off != p.window_off) {
                const int32_t sidx = p.find_overlay_slot(ln.target_off);
                if (sidx < 0 || !p.overlay_slots[sidx].composited) {
                    ov_drop_slot_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const auto& slot = p.overlay_slots[sidx];
                if (slot.opacity == 0u) {
                    ov_drop_slot_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                ox = slot.dx;
                oy = slot.dy;
                if (slot.opacity < 255u) {
                    const uint32_t a0 = (line_rgba >> 24) & 0xFFu;
                    const uint32_t a1 = (a0 * static_cast<uint32_t>(slot.opacity) + 127u) / 255u;
                    if (a1 == 0u) {
                        ov_drop_slot_.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    line_rgba = (line_rgba & 0x00FFFFFFu) | (a1 << 24);
                }
            }
            ResolvedOverlayLine rl{};
            if (!resolve_overlay_line_geom(ln, ox - off_x, oy - off_y, rl.g)) {
                ov_drop_clip_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            rl.rgba       = line_rgba;
            rl.target_off = ln.target_off;
            rl.pass       = ln.commit_pass;
            rl.mergeable  = rl.g.axis && (ln.target_off != p.window_off || ln.commit_pass != 0u);
            if (rl.mergeable) ov_merge_order_scratch_.push_back(static_cast<uint32_t>(ov_resolved_scratch_.size()));
            ov_resolved_scratch_.push_back(rl);
        }
        if (ov_merge_order_scratch_.size() < 2u) return;
        auto& R = ov_resolved_scratch_;
        auto minor0 = [](const ResolvedOverlayLine& r) noexcept { return r.g.horizontal ? r.g.ry0 : r.g.rx0; };
        auto minor1 = [](const ResolvedOverlayLine& r) noexcept { return r.g.horizontal ? r.g.ry1 : r.g.rx1; };
        auto major0 = [](const ResolvedOverlayLine& r) noexcept { return r.g.horizontal ? r.g.rx0 : r.g.ry0; };
        auto major1 = [](const ResolvedOverlayLine& r) noexcept { return r.g.horizontal ? r.g.rx1 : r.g.ry1; };
        auto same_key = [&](const ResolvedOverlayLine& a, const ResolvedOverlayLine& b) noexcept -> bool {
            return a.target_off == b.target_off && a.pass == b.pass && a.rgba == b.rgba &&
                   a.g.horizontal == b.g.horizontal && minor0(a) == minor0(b) && minor1(a) == minor1(b);
        };
        std::sort(ov_merge_order_scratch_.begin(), ov_merge_order_scratch_.end(),
                  [&](uint32_t ia, uint32_t ib) noexcept -> bool {
                      const auto& a = R[ia];
                      const auto& b = R[ib];
                      if (a.target_off != b.target_off) return reinterpret_cast<uintptr_t>(a.target_off) < reinterpret_cast<uintptr_t>(b.target_off);
                      if (a.pass != b.pass) return a.pass < b.pass;
                      if (a.rgba != b.rgba) return a.rgba < b.rgba;
                      if (a.g.horizontal != b.g.horizontal) return a.g.horizontal;
                      if (minor0(a) != minor0(b)) return minor0(a) < minor0(b);
                      if (minor1(a) != minor1(b)) return minor1(a) < minor1(b);
                      if (major0(a) != major0(b)) return major0(a) < major0(b);
                      return ia < ib;
                  });
        uint64_t merges = 0ULL;
        const size_t n = ov_merge_order_scratch_.size();
        size_t k = 0u;
        while (k < n) {
            const uint32_t first = ov_merge_order_scratch_[k];
            uint32_t keeper = first;
            int32_t lo = major0(R[first]), hi = major1(R[first]);
            size_t e = k + 1u;
            while (e < n) {
                const uint32_t idx = ov_merge_order_scratch_[e];
                if (!same_key(R[first], R[idx]) || major0(R[idx]) > hi) break;
                hi = std::max(hi, major1(R[idx]));
                keeper = std::min(keeper, idx);
                ++e;
            }
            if (e > k + 1u) {
                for (size_t m = k; m < e; ++m) {
                    const uint32_t idx = ov_merge_order_scratch_[m];
                    if (idx != keeper) { R[idx].skip = true; ++merges; }
                }
                GpuOverlayLineGeom& g = R[keeper].g;
                if (g.horizontal) { g.rx0 = lo; g.rx1 = hi; }
                else              { g.ry0 = lo; g.ry1 = hi; }
            }
            k = e;
        }
        if (merges > 0ULL) gpu_vp_line_merges_.fetch_add(merges, std::memory_order_relaxed);
    }

    uint32_t render_gpu_viewport_to_mirror(
        const GpuViewportFrameParams& p,
        ID3D11ShaderResourceView*     canvas_srv,
        const D3D11FlipRect&          scissor_rc
    ) noexcept {
        // Set only at the very end. Every early return below leaves the mirror with the previous picture (or without a
        // device at all), and the line count alone cannot say so: callers must check vp_render_ok_ before presenting.
        vp_render_ok_ = false;
        if (!ctx_ || !tex_mirror_rtv_ || !vp_vs_ || !vp_ps_ || !vp_cb_) return 0u;

        // Compute centered affine coefficients in 64-bit double for exact 0.000px precision!
        // When scoped to `scope_rc_` (PlaybackLease), render target coordinates are shifted by (-off_x, -off_y).
        const int32_t off_x = scope_rc_.empty() ? 0 : scope_rc_.x0;
        const int32_t off_y = scope_rc_.empty() ? 0 : scope_rc_.y0;
        const D3D11FlipRect rt_sc{
            std::max<int32_t>(0, scissor_rc.x0 - off_x),
            std::max<int32_t>(0, scissor_rc.y0 - off_y),
            std::min<int32_t>(swap_w_, scissor_rc.x1 - off_x),
            std::min<int32_t>(swap_h_, scissor_rc.y1 - off_y)
        };
        if (rt_sc.empty()) return 0u;
        const double vp_cx_win = 0.5 * static_cast<double>(scissor_rc.x0 + scissor_rc.x1);
        const double vp_cy_win = 0.5 * static_cast<double>(scissor_rc.y0 + scissor_rc.y1);
        const double vp_cx     = vp_cx_win - static_cast<double>(off_x);
        const double vp_cy     = vp_cy_win - static_cast<double>(off_y);
        const CanvasVpCBData cb = build_vp_cb(p, vp_cx_win, vp_cy_win, vp_cx, vp_cy);

        D3D11_MAPPED_SUBRESOURCE mb{};
        HRESULT hr_vp = std::exchange(debug_vp_map_hr_, S_OK);
        if (SUCCEEDED(hr_vp)) hr_vp = ctx_->Map(vp_cb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mb);
        if (FAILED(hr_vp) || !mb.pData) {
            if (SUCCEEDED(hr_vp)) ctx_->Unmap(vp_cb_, 0u);
            handle_device_lost_hr(hr_vp);
            return 0u;
        }
        std::memcpy(mb.pData, &cb, sizeof(cb));
        ctx_->Unmap(vp_cb_, 0u);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
        vp.Width    = static_cast<float>(swap_w_);
        vp.Height   = static_cast<float>(swap_h_);
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        D3D11_RECT sc{ rt_sc.x0, rt_sc.y0, rt_sc.x1, rt_sc.y1 };

        ctx_->OMSetRenderTargets(1u, &tex_mirror_rtv_, nullptr);
        ctx_->RSSetViewports(1u, &vp);
        ctx_->RSSetScissorRects(1u, &sc);
        ctx_->RSSetState(rs_scissor_);
        const float bf[4] = { 0.f, 0.f, 0.f, 0.f };
        ctx_->OMSetBlendState(bs_opaque_, bf, 0xFFFFFFFFu);

        ctx_->IASetInputLayout(nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->VSSetShader(vp_vs_, nullptr, 0u);
        // PR 2B: Color Profile Proofing -> precompiled proof variant (t1 = proof LUT). Same CB / samplers.
        const bool use_proof = (cb.proof[0] >= 2.0f) && vp_proof_ps_ != nullptr && canvas_srv != nullptr;
        ctx_->PSSetShader(use_proof ? vp_proof_ps_ : vp_ps_, nullptr, 0u);
        ctx_->PSSetConstantBuffers(0u, 1u, &vp_cb_);
        ID3D11SamplerState* sams[2] = { sam_trilinear_, sam_point_ };
        ctx_->PSSetSamplers(0u, 2u, sams);
        ID3D11ShaderResourceView* ps_srvs[2] = { canvas_srv, use_proof ? p.proof_lut_srv : nullptr };
        ctx_->PSSetShaderResources(0u, 2u, ps_srvs);
        ctx_->Draw(3u, 0u);
        if (use_proof) gpu_vp_proof_draws_.fetch_add(1u, std::memory_order_relaxed);

        // Unbind SRVs cleanly so future UpdateSubresource/GenerateMips never sees hazard
        ID3D11ShaderResourceView* null_srvs[2] = { nullptr, nullptr };
        ctx_->PSSetShaderResources(0u, 2u, null_srvs);

        // Draw captured overlay guide rects + lines (exact screen-space quads, alpha-blended, scissored!)
        // Painter's order: (1) overlay-slot rects, (2) overlay lines, (3) direct window_off rects (e.g. FPS pill),
        // then (4) captured overlay texts (e.g. "24.0 fps") cleanly above both lines and background pills.
        uint32_t drawn_lines = 0u;
        bool line_cb_mapped = false;
        auto ensure_line_cb = [&]() noexcept -> bool {
            if (line_cb_mapped) return true;
            if (!line_cb_ || !ctx_) return false;
            LineVpCBData lcb{ 1.0f / static_cast<float>(swap_w_), 1.0f / static_cast<float>(swap_h_), 0.f, 0.f };
            D3D11_MAPPED_SUBRESOURCE lmb{};
            const HRESULT hr_lcb = ctx_->Map(line_cb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &lmb);
            if (FAILED(hr_lcb) || !lmb.pData) {
                if (SUCCEEDED(hr_lcb)) ctx_->Unmap(line_cb_, 0u);
                handle_device_lost_hr(hr_lcb);
                return false;
            }
            std::memcpy(lmb.pData, &lcb, sizeof(lcb));
            ctx_->Unmap(line_cb_, 0u);
            line_cb_mapped = true;
            return true;
        };
        if ((!recorded_lines_.empty() || !recorded_rects_.empty()) && line_vs_ && line_ps_ && line_il_ && line_vb_ && line_cb_) {
            line_verts_scratch_.clear();
            bool verts_ok = true;
            try {
                line_verts_scratch_.reserve((recorded_lines_.size() + recorded_rects_.size()) * 6u);
            } catch (...) {
                verts_ok = false;
            }
            auto emit_rects = [&](bool want_window_off) noexcept {
                if (!verts_ok) return;
                for (const auto& rc : recorded_rects_) {
                    if (rc.on_window_off != want_window_off) continue;
                    float ox = 0.0f, oy = 0.0f;
                    uint32_t rc_rgba = rc.rgba;
                    if (rc.target_off == p.window_off) {
                        ox = 0.0f; oy = 0.0f;
                    } else {
                        const int32_t sidx = p.find_overlay_slot(rc.target_off);
                        if (sidx < 0 || !p.overlay_slots[sidx].composited) continue;
                        const auto& slot = p.overlay_slots[sidx];
                        if (slot.opacity == 0u) continue;
                        ox = static_cast<float>(slot.dx);
                        oy = static_cast<float>(slot.dy);
                        if (slot.opacity < 255u) {
                            const uint32_t a0 = (rc_rgba >> 24) & 0xFFu;
                            const uint32_t a1 = (a0 * static_cast<uint32_t>(slot.opacity) + 127u) / 255u;
                            if (a1 == 0u) continue;
                            rc_rgba = (rc_rgba & 0x00FFFFFFu) | (a1 << 24);
                        }
                    }
                    const float x0 = static_cast<float>(rc.x0 - off_x) + ox;
                    const float y0 = static_cast<float>(rc.y0 - off_y) + oy;
                    const float x1 = static_cast<float>(rc.x1 - off_x) + ox;
                    const float y1 = static_cast<float>(rc.y1 - off_y) + oy;
                    const GpuLineVert v0{ x0, y0, rc_rgba };
                    const GpuLineVert v1{ x1, y0, rc_rgba };
                    const GpuLineVert v2{ x1, y1, rc_rgba };
                    const GpuLineVert v3{ x0, y1, rc_rgba };
                    try {
                        line_verts_scratch_.push_back(v0);
                        line_verts_scratch_.push_back(v1);
                        line_verts_scratch_.push_back(v2);
                        line_verts_scratch_.push_back(v0);
                        line_verts_scratch_.push_back(v2);
                        line_verts_scratch_.push_back(v3);
                        ++drawn_lines;
                    } catch (...) {
                        verts_ok = false;
                        break;
                    }
                }
            };
            emit_rects(false);
            resolve_overlay_lines_for_render(p, off_x, off_y);
            for (const auto& rl : ov_resolved_scratch_) {
                if (!verts_ok) break;
                if (rl.skip) continue;
                const GpuOverlayLineGeom& g = rl.g;
                GpuLineVert q[4];
                if (g.axis) {
                    const float x0 = static_cast<float>(g.rx0), y0 = static_cast<float>(g.ry0);
                    const float x1 = static_cast<float>(g.rx1), y1 = static_cast<float>(g.ry1);
                    q[0] = GpuLineVert{ x0, y0, rl.rgba };
                    q[1] = GpuLineVert{ x1, y0, rl.rgba };
                    q[2] = GpuLineVert{ x1, y1, rl.rgba };
                    q[3] = GpuLineVert{ x0, y1, rl.rgba };
                } else {
                    for (int k = 0; k < 4; ++k) q[k] = GpuLineVert{ g.qx[k], g.qy[k], rl.rgba };
                }
                try {
                    line_verts_scratch_.push_back(q[0]);
                    line_verts_scratch_.push_back(q[1]);
                    line_verts_scratch_.push_back(q[2]);
                    line_verts_scratch_.push_back(q[0]);
                    line_verts_scratch_.push_back(q[2]);
                    line_verts_scratch_.push_back(q[3]);
                    ++drawn_lines;
                } catch (...) {
                    verts_ok = false;
                    break;
                }
            }
            emit_rects(true);
            if (!line_verts_scratch_.empty() && ensure_line_cb()) {
                D3D11_MAPPED_SUBRESOURCE vmb{};
                const HRESULT hr_vb = ctx_->Map(line_vb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &vmb);
                if (SUCCEEDED(hr_vb) && vmb.pData) {
                    const size_t nbytes = std::min<size_t>(
                        line_verts_scratch_.size() * sizeof(GpuLineVert),
                        kMaxGpuLines * 6u * sizeof(GpuLineVert));
                    std::memcpy(vmb.pData, line_verts_scratch_.data(), nbytes);
                    ctx_->Unmap(line_vb_, 0u);

                    const UINT stride = sizeof(GpuLineVert), offset = 0u;
                    ctx_->OMSetBlendState(bs_alpha_, bf, 0xFFFFFFFFu);
                    ctx_->IASetInputLayout(line_il_);
                    ctx_->IASetVertexBuffers(0u, 1u, &line_vb_, &stride, &offset);
                    ctx_->VSSetShader(line_vs_, nullptr, 0u);
                    ctx_->VSSetConstantBuffers(0u, 1u, &line_cb_);
                    ctx_->PSSetShader(line_ps_, nullptr, 0u);
                    ctx_->Draw(static_cast<UINT>(nbytes / sizeof(GpuLineVert)), 0u);
                } else {
                    if (SUCCEEDED(hr_vb)) ctx_->Unmap(line_vb_, 0u);
                    if (handle_device_lost_hr(hr_vb) || !dev_ || !ctx_) return drawn_lines;
                }
            }
            if (!dev_ || !ctx_) return drawn_lines;
        }

        // Draw captured overlay text sprites (e.g. CSP's "%0.1f fps" viewport readout) cleanly above rects & lines.
        if (!recorded_texts_.empty() && overlay_tex_vs_ && overlay_tex_ps_ && overlay_tex_il_ && overlay_tex_vb_ && line_cb_ && sam_point_) {
            if (!ensure_line_cb() || !dev_ || !ctx_) return drawn_lines;
            const UINT stride = sizeof(GpuTexVert), offset = 0u;
            ctx_->OMSetBlendState(bs_alpha_, bf, 0xFFFFFFFFu);
            ctx_->IASetInputLayout(overlay_tex_il_);
            ctx_->IASetVertexBuffers(0u, 1u, &overlay_tex_vb_, &stride, &offset);
            ctx_->VSSetShader(overlay_tex_vs_, nullptr, 0u);
            ctx_->VSSetConstantBuffers(0u, 1u, &line_cb_);
            ctx_->PSSetShader(overlay_tex_ps_, nullptr, 0u);
            ctx_->PSSetSamplers(0u, 1u, &sam_point_);

            uint32_t drawn_txts = 0u;
            for (const auto& tx : recorded_texts_) {
                if (tx.sprite_idx >= kTextSpriteCacheCap) continue;
                auto& sp = text_sprites_[tx.sprite_idx];
                if (sp.gen != tx.sprite_gen || sp.w <= 0 || sp.h <= 0) continue;

                float ox = 0.0f, oy = 0.0f;
                uint32_t tx_rgba = tx.rgba;
                if (tx.target_off == p.window_off) {
                    ox = 0.0f; oy = 0.0f;
                } else {
                    const int32_t sidx = p.find_overlay_slot(tx.target_off);
                    if (sidx < 0 || !p.overlay_slots[sidx].composited) continue;
                    const auto& slot = p.overlay_slots[sidx];
                    if (slot.opacity == 0u) continue;
                    ox = static_cast<float>(slot.dx);
                    oy = static_cast<float>(slot.dy);
                    if (slot.opacity < 255u) {
                        const uint32_t a0 = (tx_rgba >> 24) & 0xFFu;
                        const uint32_t a1 = (a0 * static_cast<uint32_t>(slot.opacity) + 127u) / 255u;
                        if (a1 == 0u) continue;
                        tx_rgba = (tx_rgba & 0x00FFFFFFu) | (a1 << 24);
                    }
                }
                const int32_t iox = static_cast<int32_t>(ox);
                const int32_t ioy = static_cast<int32_t>(oy);
                const int32_t sc_x0 = std::max<int32_t>(rt_sc.x0, tx.cx0 + iox - off_x);
                const int32_t sc_y0 = std::max<int32_t>(rt_sc.y0, tx.cy0 + ioy - off_y);
                const int32_t sc_x1 = std::min<int32_t>(rt_sc.x1, tx.cx1 + iox - off_x);
                const int32_t sc_y1 = std::min<int32_t>(rt_sc.y1, tx.cy1 + ioy - off_y);
                if (sc_x1 <= sc_x0 || sc_y1 <= sc_y0) continue;

                const bool sprite_ok = ensure_text_sprite_gpu(sp) && sp.srv;
                if (!dev_ || !ctx_) return drawn_lines; // device lost while creating the sprite
                if (!sprite_ok) continue;

                const float dx0 = std::floor(tx.x) + ox + static_cast<float>(sp.ox - off_x);
                const float dy0 = std::floor(tx.y) + oy + static_cast<float>(sp.oy - off_y);
                const float dx1 = dx0 + static_cast<float>(sp.w);
                const float dy1 = dy0 + static_cast<float>(sp.h);

                const GpuTexVert verts[6] = {
                    { dx0, dy0, 0.0f, 0.0f, tx_rgba },
                    { dx1, dy0, 1.0f, 0.0f, tx_rgba },
                    { dx1, dy1, 1.0f, 1.0f, tx_rgba },
                    { dx0, dy0, 0.0f, 0.0f, tx_rgba },
                    { dx1, dy1, 1.0f, 1.0f, tx_rgba },
                    { dx0, dy1, 0.0f, 1.0f, tx_rgba },
                };
                D3D11_MAPPED_SUBRESOURCE tmb{};
                const HRESULT hr_tvb = ctx_->Map(overlay_tex_vb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &tmb);
                if (SUCCEEDED(hr_tvb) && tmb.pData) {
                    std::memcpy(tmb.pData, verts, sizeof(verts));
                    ctx_->Unmap(overlay_tex_vb_, 0u);
                    D3D11_RECT tsc{ sc_x0, sc_y0, sc_x1, sc_y1 };
                    ctx_->RSSetScissorRects(1u, &tsc);
                    ctx_->PSSetShaderResources(0u, 1u, &sp.srv);
                    ctx_->Draw(6u, 0u);
                    ++drawn_txts;
                    ++drawn_lines;
                } else {
                    if (SUCCEEDED(hr_tvb)) ctx_->Unmap(overlay_tex_vb_, 0u);
                    if (handle_device_lost_hr(hr_tvb) || !dev_ || !ctx_) return drawn_lines;
                }
            }
            ID3D11ShaderResourceView* null_srv = nullptr;
            ctx_->PSSetShaderResources(0u, 1u, &null_srv);
            if (drawn_txts > 0u) {
                gpu_vp_texts_total_.fetch_add(drawn_txts, std::memory_order_relaxed);
            }
        }

        ID3D11RenderTargetView* null_rtv = nullptr;
        ctx_->OMSetRenderTargets(1u, &null_rtv, nullptr);
        vp_render_ok_ = true;
        return drawn_lines;
    }

    // Synchronizes Frame 0 GPU draw + CopyResource before Present1 on first mount so DWM never
    // latches an unrendered back buffer when AddVisual+Commit runs immediately after Present1.
    void wait_first_mount_gpu_ready() noexcept {
        if (!dev_ || !ctx_) return;
        if (!first_mount_query_) {
            D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0u };
            if (FAILED(dev_->CreateQuery(&qd, &first_mount_query_))) {
                first_mount_query_ = nullptr;
            }
        }
        if (!first_mount_query_) {
            ctx_->Flush();
            return;
        }
        ctx_->End(first_mount_query_);
        ctx_->Flush();
        first_mount_gpu_waits_.fetch_add(1, std::memory_order_relaxed);

        static const int64_t s_freq = []() noexcept {
            LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        LARGE_INTEGER t0{};
        QueryPerformanceCounter(&t0);
        for (;;) {
            const HRESULT hr = ctx_->GetData(first_mount_query_, nullptr, 0u, 0u);
            if (hr != S_FALSE) break;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const int64_t elapsed_us = (now.QuadPart > t0.QuadPart)
                ? ((now.QuadPart - t0.QuadPart) * 1000000LL) / s_freq : 0LL;
            if (elapsed_us >= 12000LL) break;
            if (elapsed_us >= 500LL) ::SwitchToThread();
            else                     _mm_pause();
        }
    }

    void release_size_resources() noexcept {
        if (tex_mirror_rtv_)  { tex_mirror_rtv_->Release();  tex_mirror_rtv_  = nullptr; }
        if (tex_mirror_surf_) { tex_mirror_surf_->Release(); tex_mirror_surf_ = nullptr; }
        if (tex_mirror_)      { tex_mirror_->Release();      tex_mirror_      = nullptr; }
        if (strip_h_tex_)     { strip_h_tex_->Release();     strip_h_tex_     = nullptr; }
        if (strip_v_tex_)     { strip_v_tex_->Release();     strip_v_tex_     = nullptr; }
        last_gpu_vp_up_ = D3D11FlipRect{};
        for (uint32_t i = 0; i < kStagingCount; ++i) {
            if (upload_tex_[i]) {
                upload_tex_[i]->Release();
                upload_tex_[i] = nullptr;
            }
        }
    }

    bool create_size_resources(int32_t w, int32_t h, bool need_gdi_staging = true) noexcept {
        release_size_resources();
        D3D11_TEXTURE2D_DESC md{};
        md.Width              = static_cast<UINT>(w);
        md.Height             = static_cast<UINT>(h);
        md.MipLevels          = 1u;
        md.ArraySize          = 1u;
        md.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
        md.SampleDesc.Count   = 1u;
        md.Usage              = D3D11_USAGE_DEFAULT;
        md.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        md.MiscFlags          = need_gdi_staging ? D3D11_RESOURCE_MISC_GDI_COMPATIBLE : 0u;
        HRESULT hr = dev_->CreateTexture2D(&md, nullptr, &tex_mirror_);
        if (FAILED(hr) || !tex_mirror_) {
            last_fail_step_.store(10u, std::memory_order_relaxed);
            last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
            release_size_resources();
            return false;
        }
        if (need_gdi_staging) {
            hr = tex_mirror_->QueryInterface(__uuidof(IDXGISurface1), reinterpret_cast<void**>(&tex_mirror_surf_));
            if (FAILED(hr) || !tex_mirror_surf_) {
                last_fail_step_.store(11u, std::memory_order_relaxed);
                last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                release_size_resources();
                return false;
            }
        }
        hr = dev_->CreateRenderTargetView(tex_mirror_, nullptr, &tex_mirror_rtv_);
        if (FAILED(hr) || !tex_mirror_rtv_) {
            last_fail_step_.store(12u, std::memory_order_relaxed);
            last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
            handle_device_lost_hr(hr);
            release_size_resources();
            return false;
        }
        init_gpu_vp_shaders();

        // PlaybackLease renders directly from GPU external_canvas_srv -> tex_mirror_ -> swap_chain_,
        // so skip allocating ~50-100 MB of unused GDI staging & strip textures!
        if (need_gdi_staging) {
            // Create small USAGE_DYNAMIC strip textures for zero-stall MAP_WRITE_DISCARD perimeter uploads
            {
                D3D11_TEXTURE2D_DESC dd{};
                dd.Width            = static_cast<UINT>(w);
                dd.Height           = static_cast<UINT>(std::min<int32_t>(h, kStripBandMax));
                dd.MipLevels        = 1u;
                dd.ArraySize        = 1u;
                dd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
                dd.SampleDesc.Count = 1u;
                dd.Usage            = D3D11_USAGE_DYNAMIC;
                dd.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
                dd.CPUAccessFlags   = D3D11_CPU_ACCESS_WRITE;
                dev_->CreateTexture2D(&dd, nullptr, &strip_h_tex_);
                dd.Width            = static_cast<UINT>(std::min<int32_t>(w, kStripBandMax));
                dd.Height           = static_cast<UINT>(h);
                dev_->CreateTexture2D(&dd, nullptr, &strip_v_tex_);
            }

            D3D11_TEXTURE2D_DESC sd{};
            sd.Width              = static_cast<UINT>(w);
            sd.Height             = static_cast<UINT>(h);
            sd.MipLevels          = 1u;
            sd.ArraySize          = 1u;
            sd.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count   = 1u;
            sd.Usage              = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags     = D3D11_CPU_ACCESS_WRITE;
            for (uint32_t i = 0; i < kStagingCount; ++i) {
                hr = dev_->CreateTexture2D(&sd, nullptr, &upload_tex_[i]);
                if (FAILED(hr) || !upload_tex_[i]) {
                    last_fail_step_.store(12u, std::memory_order_relaxed);
                    last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                    release_size_resources();
                    return false;
                }
            }
        }
        swap_w_ = w;
        swap_h_ = h;
        stage_slot_ = 0u;
        full_sync_needed_ = true;
        return true;
    }

    bool attach_scoped(HWND hwnd, const D3D11FlipRect& req_scope, AttachOwner owner) noexcept {
        const bool is_scoped = !req_scope.empty();
        const int32_t req_w = is_scoped ? req_scope.width() : 0;
        const int32_t req_h = is_scoped ? req_scope.height() : 0;
        if (req_w <= 0 || req_h <= 0 || req_w > 16384 || req_h > 16384) return false;

        HWND cur_h = active_hwnd_.load(std::memory_order_acquire);
        const AttachOwner cur_owner = attach_owner_.load(std::memory_order_acquire);
        const bool need_gdi_staging = (owner != AttachOwner::PlaybackLease);
        // Canvas visual placement == claim: PlaybackLease sits at scope_rc; ViewportFlip covers the full client
        // (req_scope is {0,0,cli_w,cli_h} there, so the offset stays 0 exactly as before).
        const RECT place{ req_scope.x0, req_scope.y0, req_scope.x1, req_scope.y1 };
        if (cur_h == hwnd && cur_owner == owner && dev_ && ctx_ && swap_chain_ && canvas_lease_.valid()) {
            const bool pos_changed = (scope_rc_.x0 != req_scope.x0 || scope_rc_.y0 != req_scope.y0);
            if (req_w == swap_w_ && req_h == swap_h_ && tex_mirror_ && (!need_gdi_staging || upload_tex_[0])) {
                if (pos_changed) {
                    scope_rc_ = req_scope;
                    last_pl_key_valid_ = false;
                    if (should_defer_mounted_lease_reshape(owner == AttachOwner::PlaybackLease, canvas_lease_.mounted(), true)) {
                        pending_lease_reshape_ = true;
                        pending_lease_place_ = place;
                        diag_reshape_while_mounted_.fetch_add(1ULL, std::memory_order_relaxed);
                    } else if (const HRESULT hr_rs = canvas_lease_.reshape(place, &place, 1u); FAILED(hr_rs)) {
                        if (!handle_device_lost_hr(hr_rs)) detach(AttachOwner::None, true);
                        return false;
                    }
                }
                return true;
            }
            // Resize swapchain & recreate mirror/staging textures cleanly
            ctx_->ClearState();
            ctx_->Flush();
            release_size_resources();
            HRESULT hr = debug_resize_hr_;
            debug_resize_hr_ = S_OK;
            if (SUCCEEDED(hr)) {
                hr = swap_chain_->ResizeBuffers(
                    3u, static_cast<UINT>(req_w), static_cast<UINT>(req_h),
                    DXGI_FORMAT_B8G8R8A8_UNORM, 0u
                );
            }
            if (FAILED(hr)) {
                last_fail_step_.store(9u, std::memory_order_relaxed);
                last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                if (handle_device_lost_hr(hr)) return false;   // P1-11
                detach(AttachOwner::None, true);               // P0-3: Canvas layer only
                return false;
            }
            if (!create_size_resources(req_w, req_h, need_gdi_staging)) {
                const HRESULT csr_hr = static_cast<HRESULT>(last_fail_hr_.load(std::memory_order_relaxed));
                if (!handle_device_lost_hr(csr_hr)) detach(AttachOwner::None, true);
                return false;
            }
            scope_rc_ = (owner == AttachOwner::PlaybackLease) ? req_scope : D3D11FlipRect{};
            last_pl_key_valid_ = false;
            if (should_defer_mounted_lease_reshape(owner == AttachOwner::PlaybackLease, canvas_lease_.mounted(), true)) {
                pending_lease_reshape_ = true;
                pending_lease_place_ = place;
                diag_reshape_while_mounted_.fetch_add(1ULL, std::memory_order_relaxed);
            } else if (const HRESULT hr_rs = canvas_lease_.reshape(place, &place, 1u); FAILED(hr_rs)) {
                if (!handle_device_lost_hr(hr_rs)) detach(AttachOwner::None, true);
                return false;
            }
            return true;
        }

        // Switching HWNDs or owners (detach old visual WITHOUT destroying dev_/ctx_!)
        if (cur_h != nullptr) {
            detach(AttachOwner::None, true);
        }

        CompositionHost& host = composition_host();
        if (host.permanently_disabled()) {
            last_fail_step_.store(1u, std::memory_order_relaxed);
            permanently_disabled_.store(true, std::memory_order_relaxed);
            return false;
        }
        // P1-10: 0x88980801 (WINDOW_ALREADY_COMPOSED, e.g. hot-reload overlap) is transient: back off cheaply
        // without building a swapchain, never permanently disable.
        if (host.in_backoff()) {
            last_fail_step_.store(8u, std::memory_order_relaxed);
            last_fail_hr_.store(static_cast<uint32_t>(kDcompErrWindowAlreadyComposed), std::memory_order_relaxed);
            return false;
        }
        if (attach_retry_at_ms_ != 0ULL && GetTickCount64() < attach_retry_at_ms_) return false;
        if (!ensure_device()) {
            return false;
        }

        if (owner == AttachOwner::PlaybackLease && warm_pl_sc_ != nullptr && warm_pl_hwnd_ == hwnd && !warm_pl_stale_) {
            swap_chain_          = warm_pl_sc_;          warm_pl_sc_          = nullptr;
            tex_mirror_          = warm_pl_mirror_;      warm_pl_mirror_      = nullptr;
            tex_mirror_rtv_      = warm_pl_mirror_rtv_;  warm_pl_mirror_rtv_  = nullptr;
            tex_mirror_surf_     = warm_pl_mirror_surf_; warm_pl_mirror_surf_ = nullptr;
            swap_w_              = warm_pl_w_;           warm_pl_w_           = 0;
            swap_h_              = warm_pl_h_;           warm_pl_h_           = 0;
            warm_pl_hwnd_        = nullptr;
            warm_pl_has_state_   = false;
            warm_pl_stale_       = false;
            if (req_w == swap_w_ && req_h == swap_h_ && tex_mirror_ && tex_mirror_rtv_) {
                swapchain_reuses_.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (ctx_) {
                    ctx_->ClearState();
                    ctx_->Flush();
                }
                release_size_resources();
                HRESULT hr_r = debug_resize_hr_;
                debug_resize_hr_ = S_OK;
                if (SUCCEEDED(hr_r)) {
                    hr_r = swap_chain_->ResizeBuffers(
                        3u, static_cast<UINT>(req_w), static_cast<UINT>(req_h),
                        DXGI_FORMAT_B8G8R8A8_UNORM, 0u
                    );
                }
                if (SUCCEEDED(hr_r) && create_size_resources(req_w, req_h, false)) {
                    swapchain_reuses_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    const HRESULT eff_hr = FAILED(hr_r)
                        ? hr_r
                        : static_cast<HRESULT>(last_fail_hr_.load(std::memory_order_relaxed));
                    if (handle_device_lost_hr(eff_hr)) return false;
                    release_size_resources();
                    swap_chain_->Release();
                    swap_chain_ = nullptr;
                    swap_w_ = 0;
                    swap_h_ = 0;
                }
            }
        } else {
            if (owner == AttachOwner::PlaybackLease && warm_pl_sc_ != nullptr && warm_pl_stale_) {
                swapchain_stale_drops_.fetch_add(1, std::memory_order_relaxed);
            }
            release_warm_playback_swapchain();
        }

        if (!swap_chain_) {
            IDXGIDevice* dxgi_dev = nullptr;
            HRESULT hr = dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
            if (FAILED(hr) || !dxgi_dev) {
                last_fail_step_.store(4u, std::memory_order_relaxed);
                last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                handle_device_lost_hr(hr);
                return false;
            }

            IDXGIAdapter* adapter = nullptr;
            IDXGIFactory2* factory2 = nullptr;
            hr = dxgi_dev->GetAdapter(&adapter);
            if (SUCCEEDED(hr) && adapter) {
                hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2));
                adapter->Release();
            }
            if (FAILED(hr) || !factory2) {
                last_fail_step_.store(5u, std::memory_order_relaxed);
                last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                dxgi_dev->Release();
                handle_device_lost_hr(hr);
                return false;
            }

            DXGI_SWAP_CHAIN_DESC1 scd{};
            scd.Width              = static_cast<UINT>(req_w);
            scd.Height             = static_cast<UINT>(req_h);
            scd.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
            scd.Stereo             = FALSE;
            scd.SampleDesc.Count   = 1u;
            scd.SampleDesc.Quality = 0u;
            scd.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount        = 3u;
            scd.Scaling            = DXGI_SCALING_STRETCH;
            scd.SwapEffect         = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.AlphaMode          = DXGI_ALPHA_MODE_IGNORE;
            scd.Flags              = 0u;
            hr = factory2->CreateSwapChainForComposition(dev_, &scd, nullptr, &swap_chain_);
            if (FAILED(hr) && !is_device_lost_hr(hr)) {
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; // older drivers know only this flip model
                hr = factory2->CreateSwapChainForComposition(dev_, &scd, nullptr, &swap_chain_);
            }
            factory2->Release();
            if (FAILED(hr) || !swap_chain_) {
                last_fail_step_.store(6u, std::memory_order_relaxed);
                last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
                dxgi_dev->Release();
                if (!handle_device_lost_hr(hr)) {
                    attach_retry_at_ms_ = GetTickCount64() + kDeviceCreateRetryMs;
                    detach(AttachOwner::None, false);
                }
                return false;
            }
            attach_retry_at_ms_ = 0ULL;

            dxgi_dev->Release();
            swapchain_creates_.fetch_add(1, std::memory_order_relaxed);

            if (!create_size_resources(req_w, req_h, need_gdi_staging)) {
                const HRESULT csr_hr = static_cast<HRESULT>(last_fail_hr_.load(std::memory_order_relaxed));
                if (!handle_device_lost_hr(csr_hr)) {
                    attach_retry_at_ms_ = GetTickCount64() + kDeviceCreateRetryMs;
                    detach(AttachOwner::None, false);
                }
                return false;
            }
        }

        // Engine 83 PR 1: the shared CompositionHost owns the DComp device, the per-HWND target and the
        // Canvas visual. Nothing is AddVisual'd or Commit()ted until the first successful Present1 (I1).
        HRESULT ahr = S_OK;
        canvas_lease_ = host.acquire(hwnd, CompositionLayer::Canvas, dev_, device_gen_.load(std::memory_order_acquire),
                                     swap_chain_, place, &place, 1u, &ahr);
        if (!canvas_lease_.valid()) {
            last_fail_step_.store(host.permanently_disabled() ? 1u
                                  : (ahr == kDcompErrWindowAlreadyComposed ? 8u : 7u), std::memory_order_relaxed);
            last_fail_hr_.store(static_cast<uint32_t>(ahr), std::memory_order_relaxed);
            if (host.permanently_disabled()) permanently_disabled_.store(true, std::memory_order_relaxed);
            detach(AttachOwner::None, false);
            return false;
        }

        scope_rc_ = (owner == AttachOwner::PlaybackLease) ? req_scope : D3D11FlipRect{};
        attach_owner_.store(owner, std::memory_order_release);
        active_hwnd_.store(hwnd, std::memory_order_release);
        if (owner == AttachOwner::ViewportFlip) host.register_device_user(CompositionDeviceUser::Engine72);
        return true;
    }

    // Every successful Present1 flows through here: the first one mounts the Canvas visual and Commit()s (I1),
    // later ones activate pending claim growth (P1-8b). Failures route device loss to the host (P1-11).
    bool on_canvas_presented(HRESULT hr_pres) noexcept {
        if (FAILED(debug_present_hr_)) {
            hr_pres = debug_present_hr_;
            debug_present_hr_ = S_OK;
        }
        // Any Canvas Present1 (ViewportFlip or PlaybackLease) replaces what the swapchain shows.
        last_pl_key_valid_ = false;
        if (FAILED(hr_pres)) {
            handle_device_lost_hr(hr_pres);
            return false;
        }
        {
            LARGE_INTEGER pq{};
            QueryPerformanceCounter(&pq);
            composition_host().record_present_qpc(static_cast<uint64_t>(pq.QuadPart), CompositionLayer::Canvas);
        }
        const HRESULT hr = canvas_lease_.present();
        if (FAILED(hr)) {
            last_fail_step_.store(14u, std::memory_order_relaxed);   // first-present AddVisual / Commit failed
            last_fail_hr_.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
            handle_device_lost_hr(hr);
            return false;
        }
        return true;
    }

    bool ensure_for_hwnd(HWND hwnd, int32_t cli_w, int32_t cli_h) noexcept {
        return attach_scoped(hwnd, D3D11FlipRect{ 0, 0, cli_w, cli_h }, AttachOwner::ViewportFlip);
    }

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
    AccRgbFn  fn_acc_alpha_  = nullptr;
    std::atomic<uint64_t> external_layer_vram_{0ULL};

    HMODULE              h_d3d11_         = nullptr;
    HMODULE              h_d3dcompiler_   = nullptr;
    ID3D11Device*        dev_             = nullptr;
    ID3D11DeviceContext* ctx_             = nullptr;
    IDXGISwapChain1*     swap_chain_      = nullptr;
    ID3D11Texture2D*     tex_mirror_      = nullptr;
    ID3D11RenderTargetView* tex_mirror_rtv_ = nullptr;
    IDXGISurface1*       tex_mirror_surf_ = nullptr;
    HWND                 warm_pl_hwnd_    = nullptr;
    int32_t              warm_pl_w_       = 0;
    int32_t              warm_pl_h_       = 0;
    IDXGISwapChain1*     warm_pl_sc_      = nullptr;
    ID3D11Texture2D*     warm_pl_mirror_  = nullptr;
    ID3D11RenderTargetView* warm_pl_mirror_rtv_ = nullptr;
    IDXGISurface1*       warm_pl_mirror_surf_   = nullptr;
    static constexpr int32_t  kStripBandMax = 256;
    ID3D11Texture2D*     upload_tex_[kStagingCount]{};
    ID3D11Texture2D*     strip_h_tex_     = nullptr;
    ID3D11Texture2D*     strip_v_tex_     = nullptr;
    // Engine 83 PR 1: DComp device / targets / visuals live in CompositionHost. own_host_ keeps the presenter
    // default-constructible for headless tests; dllmain binds the process-wide host via set_composition_host().
    // Declared before canvas_lease_ so the lease is destroyed first.
    CompositionHost      own_host_;
    CompositionHost*     host_            = nullptr;
    VisualLease          canvas_lease_;
    uint64_t             last_pl_key_       = 0ULL;    // playback_lease_frame_key of the frame last presented
    bool                 last_pl_key_valid_ = false;   // false after detach / any other Canvas Present1
    bool                 last_pl_state_valid_  = false;
    uint64_t             last_pl_content_gen_  = 0ULL;
    uint64_t             last_pl_tile_seq_     = 0ULL;
    uint64_t             last_pl_proof_key_    = 0ULL;
    bool                 last_pl_blank_white_  = false;
    bool                 last_pl_all_surround_ = false;
    uint64_t             last_pl_ov_hash_      = 0ULL;
    bool                 warm_pl_has_state_    = false;
    bool                 warm_pl_stale_        = false;
    uint64_t             warm_pl_content_gen_  = 0ULL;
    uint64_t             warm_pl_tile_seq_     = 0ULL;
    uint64_t             warm_pl_proof_key_    = 0ULL;
    bool                 warm_pl_blank_white_  = false;
    bool                 warm_pl_all_surround_ = false;
    uint64_t             warm_pl_ov_hash_      = 0ULL;
    ID3D11Query*         first_mount_query_    = nullptr;
    std::atomic<uint64_t> identical_present_skips_{0};
    HRESULT              debug_resize_hr_  = S_OK;   // test seam: forced ResizeBuffers failure
    HRESULT              debug_present_hr_ = S_OK;   // test seam: forced Present1 failure
    std::atomic<uint64_t> device_losts_{0};

    // Engine 72v2 GPU Direct Viewport resources
    GpuCanvasTexSlot          canvas_slots_[kCanvasCacheSlots]{};
    uint64_t                  canvas_lru_clock_ = 0;
    std::vector<uint32_t>     canvas_stage_buf_;
    std::vector<uint32_t>     tile_stage_buf_;
    std::vector<uint32_t>     strip_stage_buf_;
    std::vector<GpuRecordedOverlayLine> recorded_lines_;
    std::vector<GpuRecordedOverlayRect> recorded_rects_;
    std::vector<GpuRecordedOverlayText> recorded_texts_;
    GpuTextSpriteSlot                   text_sprites_[kTextSpriteCacheCap]{};
    uint64_t                            text_sprite_lru_clock_ = 0ULL;
    uint64_t                            text_sprite_gen_clock_ = 0ULL;
    std::vector<GpuLineVert>  line_verts_scratch_;
    std::vector<ResolvedOverlayLine> ov_resolved_scratch_;
    std::vector<uint32_t>     ov_merge_order_scratch_;
    uint32_t                  overlay_commit_seq_ = 0u;
    std::atomic<uint64_t>     gpu_vp_line_merges_{0};
    ID3D11VertexShader*       vp_vs_          = nullptr;
    ID3D11PixelShader*        vp_ps_          = nullptr;
    ID3D11PixelShader*        vp_proof_ps_    = nullptr; // PR 2B: precompiled vp_ps_ + proof LUT (kVpProofPS)
    std::atomic<uint64_t>     gpu_vp_proof_draws_{0};
    ID3D11Buffer*             vp_cb_          = nullptr;
    ID3D11SamplerState*       sam_trilinear_  = nullptr;
    ID3D11SamplerState*       sam_point_      = nullptr;
    ID3D11VertexShader*       line_vs_        = nullptr;
    ID3D11PixelShader*        line_ps_        = nullptr;
    ID3D11InputLayout*        line_il_        = nullptr;
    ID3D11Buffer*             line_cb_        = nullptr;
    ID3D11Buffer*             line_vb_        = nullptr;
    ID3D11VertexShader*       overlay_tex_vs_ = nullptr;
    ID3D11PixelShader*        overlay_tex_ps_ = nullptr;
    ID3D11InputLayout*        overlay_tex_il_ = nullptr;
    ID3D11Buffer*             overlay_tex_vb_ = nullptr;
    ID3D11RasterizerState*    rs_scissor_     = nullptr;
    ID3D11BlendState*         bs_alpha_       = nullptr;
    ID3D11BlendState*         bs_opaque_      = nullptr;

    int32_t              swap_w_           = 0;
    int32_t              swap_h_           = 0;
    uint32_t             stage_slot_       = 0;
    bool                 full_sync_needed_ = true;
    bool                 prev_hud_active_  = false;
    bool                 prev_full_canvas_overlay_ = false;
    D3D11FlipRect        last_gpu_vp_up_{};
    D3D11FlipRect        scope_rc_{};
    bool                 pending_lease_reshape_ = false;
    RECT                 pending_lease_place_{};
    ID3D11Texture2D*     bb_stage_              = nullptr;
    bool                 bb_stage_queued_       = false;
    bool                 bb_last_valid_         = false;
    uint32_t             bb_last_bgra_[16]{};
    bool                 s0_sample_valid_       = false;
    uint32_t             s0_sample_bgra_[16]{};
    std::atomic<uint64_t> diag_reshape_while_mounted_{0};
    uint64_t             dedicated_vram_bytes_ = 0ULL;
    uint64_t             last_dump_check_ms_ = 0ULL;

    std::atomic<HWND>        active_hwnd_{nullptr};
    std::atomic<AttachOwner> attach_owner_{AttachOwner::None};
    std::atomic<uint64_t>    device_gen_{0ULL};
    std::atomic<bool>        permanently_disabled_{false};
    static constexpr uint64_t kDeviceCreateRetryMs = 5000ULL;
    uint64_t                 create_retry_at_ms_ = 0ULL; // UI thread
    uint64_t                 attach_retry_at_ms_ = 0ULL; // UI thread
    HRESULT                  debug_vp_map_hr_    = S_OK;
    bool                     vp_render_ok_       = false; // last render_gpu_viewport_to_mirror() finished
    bool                     lease_fail_hard_    = false; // last try_present_playback_lease() failed on the GPU's side
    std::atomic<uint64_t> presents_{0};
    std::atomic<uint64_t> full_syncs_{0};
    std::atomic<uint64_t> aborts_{0};
    std::atomic<uint64_t> gdi_overlay_hits_{0};
    std::atomic<uint64_t> gpu_vp_presents_{0};
    std::atomic<uint64_t> gpu_vp_uploads_{0};
    std::atomic<uint64_t> gpu_vp_lines_total_{0};
    std::atomic<uint64_t> gpu_vp_texts_total_{0};
    std::atomic<uint64_t> text_sprite_cache_hits_{0};
    std::atomic<uint64_t> text_sprite_cache_misses_{0};
    std::atomic<uint64_t> stale_vp_guards_{0};
    std::atomic<uint64_t> swapchain_creates_{0};
    std::atomic<uint64_t> swapchain_reuses_{0};
    std::atomic<uint64_t> swapchain_stale_drops_{0};
    std::atomic<uint64_t> first_mount_gpu_waits_{0};
    std::atomic<uint64_t> ov_drop_slot_{0};
    std::atomic<uint64_t> ov_drop_clip_{0};
    std::atomic<uint32_t> last_fail_step_{0};
    std::atomic<uint32_t> last_fail_hr_{0};
    WindowInvalidateFn    window_invalidate_fn_ = nullptr;
};

} // namespace csp_turbo
