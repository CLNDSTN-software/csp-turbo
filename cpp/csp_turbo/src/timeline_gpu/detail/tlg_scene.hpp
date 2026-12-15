#pragma once
// Engine 83 (GPU Timeline) — pure scene lowering: geometry (visual scope, claims, holes), coordinate-model
// detection, playhead primitives, the per-frame FrameDesc and the VRAM plan. No CSP access, no D3D.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/.

#include "tlg_types.hpp"

#include <algorithm>
#include <cstdint>

namespace csp_turbo::tlg {

inline RECT rc_intersect(const RECT& a, const RECT& b) noexcept { return comp_rect_intersect(a, b); }
inline bool rc_empty(const RECT& r) noexcept { return comp_rect_empty(r); }
inline RECT rc_offset(const RECT& r, int32_t dx, int32_t dy) noexcept {
    return RECT{ r.left + dx, r.top + dy, r.right + dx, r.bottom + dy };
}
inline int64_t rc_area(const RECT& r) noexcept {
    return rc_empty(r) ? 0 : static_cast<int64_t>(r.right - r.left) * static_cast<int64_t>(r.bottom - r.top);
}
inline bool rc_contains(const RECT& outer, const RECT& inner) noexcept {
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right && inner.bottom <= outer.bottom;
}

// Detects how ConvertToWindow rects map to client pixels by matching CSP's own cache dimensions (Q5 formulas).
// Returns Unknown when neither model reproduces BOTH caches exactly (the lease then stays Stock).
inline CoordModel detect_coord_model(const RECT& ruler_win, int32_t rcw, int32_t rch,
                                     const RECT& clip_win, int32_t ccw, int32_t cch, DpiScale s) noexcept {
    if (rcw <= 0 || rch <= 0 || ccw <= 0 || cch <= 0) return CoordModel::Unknown;
    auto logical_ok = [&](const RECT& r, int32_t cw, int32_t ch) noexcept {
        const bool w_ok = (cw == cache_extent(r.left, r.right, s)) || (cw == blit_extent(r.left, r.right, s));
        const bool h_ok = (ch == cache_extent(r.top, r.bottom, s)) || (ch == blit_extent(r.top, r.bottom, s));
        return w_ok && h_ok;
    };
    auto device_ok = [&](const RECT& r, int32_t cw, int32_t ch) noexcept {
        return cw == (r.right - r.left) && ch == (r.bottom - r.top);
    };
    const bool lg = logical_ok(ruler_win, rcw, rch) && logical_ok(clip_win, ccw, cch);
    if (s.is_one()) return lg ? CoordModel::Logical : CoordModel::Unknown;
    const bool dv = device_ok(ruler_win, rcw, rch) && device_ok(clip_win, ccw, cch);
    if (lg && !dv) return CoordModel::Logical;
    if (dv && !lg) return CoordModel::Device;
    return CoordModel::Unknown;
}

// Destination of a cache blit in client pixels: x, y, w, h scaled independently (the +0x1D8 wrapper).
inline RECT cache_dst_rect(const RECT& win, DpiScale s, CoordModel m) noexcept {
    if (m != CoordModel::Logical || s.is_one()) return win;
    const int32_t x = dpi_round_i(win.left, s), y = dpi_round_i(win.top, s);
    return RECT{ x, y, x + blit_extent(win.left, win.right, s), y + blit_extent(win.top, win.bottom, s) };
}

// Visual scope (P1-14): PWTrackListView rect in device pixels (dpi_round per edge) ∩ parent dock clip ∩ client.
// Claims = (ruler pane ∩ visual) minus holes (vertical / horizontal scrollbars, select-cut corner, Title column).
// Everything else inside the visual is an alpha = 0 hole so native GDI shows through.
struct Geometry {
    bool       ok = false;
    DpiScale   s{};
    CoordModel model = CoordModel::Unknown;
    RECT       visual{};          // client px
    RectSet8   claims{};          // client px
    RECT       claim_bounds{};    // client px
    RECT       ruler_dev{};       // client px, per-edge rounding
    RECT       clip_dev{};
    RECT       ruler_dst{};       // client px, where CSP blits the ruler cache (x,y,w,h rounding)
    RECT       body_dst{};
    int64_t    claim_px = 0;
    bool operator==(const Geometry& o) const noexcept {
        if (ok != o.ok || !(s == o.s) || model != o.model || claims.n != o.claims.n) return false;
        if (!comp_rect_equal(visual, o.visual) || !comp_rect_equal(ruler_dst, o.ruler_dst) ||
            !comp_rect_equal(body_dst, o.body_dst)) return false;
        for (uint8_t i = 0; i < claims.n; ++i) if (!comp_rect_equal(claims.r[i], o.claims.r[i])) return false;
        return true;
    }
};

inline Geometry build_geometry(const LiveSample& ls, CoordModel model) noexcept {
    Geometry g{};
    g.s = ls.dpi;
    g.model = model;
    if (!ls.valid || model == CoordModel::Unknown) return g;
    const ViewRects& v = ls.rects;
    const RECT list_dev   = rect_to_device(v.list, ls.dpi, model);
    const RECT parent_dev = rc_empty(v.parent) ? list_dev : rect_to_device(v.parent, ls.dpi, model);
    g.ruler_dev = rect_to_device(v.ruler, ls.dpi, model);
    g.clip_dev  = rect_to_device(v.clip, ls.dpi, model);
    g.visual = rc_intersect(rc_intersect(list_dev, parent_dev), ls.client);
    if (rc_empty(g.visual) || rc_empty(g.ruler_dev) || rc_empty(g.clip_dev)) return g;
    g.ruler_dst = cache_dst_rect(v.ruler, ls.dpi, model);
    g.body_dst  = cache_dst_rect(v.clip, ls.dpi, model);
    const RECT holes[4] = {
        rect_to_device(v.vscroll, ls.dpi, model), rect_to_device(v.hscroll, ls.dpi, model),
        rect_to_device(v.corner, ls.dpi, model),  rect_to_device(v.title, ls.dpi, model),
    };
    bool ovf = false;
    g.claims = subtract_rects(rc_intersect(g.ruler_dev, g.visual), holes, 4u, &ovf);
    if (ovf || g.claims.n == 0) { g.claims = RectSet8{}; return g; }   // never claim a superset of the GPU pixels
    g.claim_bounds = g.claims.r[0];
    for (uint8_t i = 0; i < g.claims.n; ++i) {
        const RECT& c = g.claims.r[i];
        g.claim_px += rc_area(c);
        g.claim_bounds.left   = (std::min)(g.claim_bounds.left, c.left);
        g.claim_bounds.top    = (std::min)(g.claim_bounds.top, c.top);
        g.claim_bounds.right  = (std::max)(g.claim_bounds.right, c.right);
        g.claim_bounds.bottom = (std::max)(g.claim_bounds.bottom, c.bottom);
    }
    g.ok = true;
    return g;
}

// A playhead span drawn on the window GC from logical view-local x with width w (independent x / w rounding).
inline void log_span_to_dev(const RECT& view_win, int32_t x_local, int32_t w_local, DpiScale s, CoordModel m,
                            int32_t& out_x, int32_t& out_w) noexcept {
    if (s.is_one() || m == CoordModel::Unknown) { out_x = view_win.left + x_local; out_w = w_local; return; }
    if (m == CoordModel::Logical) {
        out_x = dpi_round_i(view_win.left + x_local, s);
    } else {
        out_x = view_win.left + dpi_round_i(x_local, s);
    }
    out_w = dpi_round_i(w_local, s);
    if (w_local > 0 && out_w < 1) out_w = 1;
}

// Gate 4.6: x0 = FTP(cur, fw) - sx, x1 = FTP(cur + 1, fw) - sx.
//   IndicatorMode == 1: band [x0, x1 + 1) in 0x4B @ 0x7F, then a 1 px line at x0 in 0x4C @ 0xFF.
//   otherwise:          a 1 px line at x0 in 0x4B @ 0x7F.
struct PlayheadPrims {
    bool     band = false;
    int32_t  band_x0 = 0, band_x1 = 0;   // client px, [x0, x1)
    uint32_t band_rgb = 0u; uint32_t band_a = 0u;
    int32_t  line_x0 = 0, line_x1 = 0;
    uint32_t line_rgb = 0u; uint32_t line_a = 0u;
    int32_t  y0 = 0, y1 = 0;
};

inline PlayheadPrims playhead_prims(const Cursor& c, const RulerKey& rk, const RECT& ruler_win, const RECT& ruler_dev,
                                    DpiScale s, CoordModel m) noexcept {
    PlayheadPrims p{};
    // FTP(frame) - sx in 64-bit, saturated to +-2^26 logical px (never reached by a real timeline: 100k frames at
    // 200 px/frame is 2e7): a NaN / Inf / huge frame (FTP -> INT32_MIN) or a garbage sx can never wrap into a
    // negative-width span, and dpi_round_i() of the result stays in int32 at 1000% DPI.
    auto sat = [](int64_t v) noexcept {
        constexpr int64_t kLim = int64_t{ 1 } << 26;
        return static_cast<int32_t>(v < -kLim ? -kLim : (v > kLim ? kLim : v));
    };
    const int32_t x0 = sat(static_cast<int64_t>(frame_to_px(c.frame, rk.fw)) - rk.sx);
    const int32_t x1 = sat(static_cast<int64_t>(frame_to_px(c.frame + 1.0, rk.fw)) - rk.sx);
    p.y0 = ruler_dev.top;
    p.y1 = ruler_dev.bottom;
    int32_t lx = 0, lw = 0;
    log_span_to_dev(ruler_win, x0, 1, s, m, lx, lw);
    p.line_x0 = lx; p.line_x1 = lx + lw;
    if (c.indicator_mode == 1) {
        int32_t bx = 0, bw = 0;
        log_span_to_dev(ruler_win, x0, (x1 + 1) - x0, s, m, bx, bw);
        p.band = bw > 0;
        p.band_x0 = bx; p.band_x1 = bx + bw;
        p.band_rgb = c.band_rgb; p.band_a = 0x7Fu;
        p.line_rgb = c.line_rgb; p.line_a = 0xFFu;
    } else {
        p.line_rgb = c.band_rgb; p.line_a = 0x7Fu;
    }
    return p;
}

// Solid (opaque) Temp Loop primitives in client pixels, produced by temp_loop_prims() in timeline_temp_loop.hpp.
struct SolidPrim { RECT rc{}; COLORREF col = 0; };
struct TempLoopPrims { SolidPrim p[8]{}; uint8_t n = 0; RECT clip{}; };

// PR 3: which device window of a (possibly overscan) source texture maps onto the view's destination rect.
// off = top-left device texel of the current viewport inside the texture; vp = viewport device extent (the size
// CSP's own viewport cache would have). A viewport-only source has off = 0 and vp = the texture dims.
struct SrcWindow {
    int32_t off_x = 0, off_y = 0;
    int32_t vp_w = 0, vp_h = 0;
    bool operator==(const SrcWindow& o) const noexcept {
        return off_x == o.off_x && off_y == o.off_y && vp_w == o.vp_w && vp_h == o.vp_h;
    }
};

// Everything the renderer needs for one frame, in VISUAL-LOCAL device pixels (visual.left/top = 0,0).
struct FrameDesc {
    int32_t  w = 0, h = 0;
    RectSet8 claims{};
    RECT     ruler_dst{}; int32_t ruler_cw = 0, ruler_ch = 0;
    RECT     body_dst{};  int32_t body_cw = 0,  body_ch = 0;
    SrcWindow ruler_win{}, body_win{};   // PR 3 overscan sample windows (vp 0 = the whole source)
    PlayheadPrims ph{};
    TempLoopPrims loop{};
    uint32_t clear_rgb = 0u;
};

inline FrameDesc lower_frame(const Geometry& g, const PlayheadPrims& ph_client, const TempLoopPrims& loop_client,
                             int32_t ruler_cw, int32_t ruler_ch, int32_t body_cw, int32_t body_ch,
                             uint32_t clear_rgb) noexcept {
    FrameDesc f{};
    if (!g.ok) return f;
    const int32_t ox = -g.visual.left, oy = -g.visual.top;
    f.w = g.visual.right - g.visual.left;
    f.h = g.visual.bottom - g.visual.top;
    f.claims = g.claims;
    for (uint8_t i = 0; i < f.claims.n; ++i) f.claims.r[i] = rc_offset(f.claims.r[i], ox, oy);
    f.ruler_dst = rc_offset(g.ruler_dst, ox, oy); f.ruler_cw = ruler_cw; f.ruler_ch = ruler_ch;
    f.body_dst  = rc_offset(g.body_dst, ox, oy);  f.body_cw = body_cw;   f.body_ch = body_ch;
    f.ruler_win = SrcWindow{ 0, 0, ruler_cw, ruler_ch };
    f.body_win  = SrcWindow{ 0, 0, body_cw, body_ch };
    f.ph = ph_client;
    f.ph.band_x0 += ox; f.ph.band_x1 += ox; f.ph.line_x0 += ox; f.ph.line_x1 += ox;
    f.ph.y0 += oy; f.ph.y1 += oy;
    f.loop = loop_client;
    for (uint8_t i = 0; i < f.loop.n; ++i) f.loop.p[i].rc = rc_offset(f.loop.p[i].rc, ox, oy);
    f.loop.clip = rc_offset(f.loop.clip, ox, oy);
    f.clear_rgb = clear_rgb;
    return f;
}

// VRAM plan (P1-16): triple-buffered FLIP_DISCARD swapchain (3 buffers, zero 60Hz DWM stall) + Body + Ruler +
// Under + Compose + 16-row parity staging. Over budget -> Stock, never a partial render.
inline constexpr uint32_t kSwapBuffers   = 3u;
inline constexpr uint32_t kParityRows    = 16u;
inline uint64_t vram_plan_bytes(int32_t w, int32_t h, int32_t body_cw, int32_t body_ch,
                                int32_t ruler_cw, int32_t ruler_ch) noexcept {
    auto sz = [](int32_t a, int32_t b) noexcept -> uint64_t {
        return (a > 0 && b > 0) ? static_cast<uint64_t>(a) * static_cast<uint64_t>(b) * 4ULL : 0ULL;
    };
    const uint64_t frame = sz(w, h);
    return frame * kSwapBuffers + sz(body_cw, body_ch) + sz(ruler_cw, ruler_ch) + frame /*under*/ + frame /*compose*/ +
           sz(w, static_cast<int32_t>(kParityRows));
}
inline bool vram_plan_fits(uint64_t bytes, uint32_t budget_mb) noexcept {
    return bytes <= static_cast<uint64_t>(budget_mb) * 1024ULL * 1024ULL;
}

// ---------------------------------------------------------------------------------------------
// PR 3: DPI-aware GPU overscan (pan / v-scroll without CPU draws or uploads).
// ---------------------------------------------------------------------------------------------
inline constexpr int32_t kOvAheadX   = 1024;   // logical px ahead of a horizontal pan
inline constexpr int32_t kOvBehindX  = 256;
inline constexpr int32_t kOvAheadY   = 256;    // Body only: logical px ahead of a vertical pan
inline constexpr int32_t kOvBehindY  = 64;
inline constexpr int32_t kOvSymX     = 512;    // pan start / scrub-then-pan: no direction yet
inline constexpr int32_t kOvSymY     = 128;
inline constexpr int32_t kOvMaxTexW  = 8192;   // harvest_seh's PWOffscreen limits
inline constexpr int32_t kOvMaxTexH  = 4096;
// Reversal-tolerant pan: once the horizontal pan direction flipped inside the current gesture, the 1024 / 256
// ahead / behind split re-misses on every zigzag; the same total width split evenly covers +-640 either way.
inline constexpr int32_t kOvRevX     = (kOvAheadX + kOvBehindX) / 2;
// PWTrackListView::ScrollImpl (0x14323FC30) keeps ruler.sx == clip.sx == list_sx - 200, list_sx >= 0: the views'
// left margin makes sx legitimately negative (-200 .. -1) in the default opening view. The valid minimum is
// sx - list_sx; a list_sx that does not sit within [sx, sx + kOvMaxListMargin] is ignored (legacy max(0, sx) clamp).
inline constexpr int32_t kOvNoListSx       = INT32_MIN;
inline constexpr int32_t kOvMaxListMargin  = 1024;

// Largest leading (left) padding that never spoofs a scroll below CSP's own minimum (pure).
inline int32_t max_pad_left(int32_t sx, int32_t list_sx) noexcept {
    if (list_sx != kOvNoListSx) {
        const int64_t margin = static_cast<int64_t>(list_sx) - static_cast<int64_t>(sx);
        if (margin >= 0 && margin <= kOvMaxListMargin) return (std::max)(0, list_sx);
    }
    return (std::max)(0, sx);
}

struct OverscanInput {
    int32_t  sx = 0, sy = 0;              // current scroll (logical)
    int32_t  prev_sx = 0, prev_sy = 0;    // previous scroll: d = cur - prev gives the pan direction
    int32_t  x0 = 0, y0 = 0;              // view window origin (logical, ConvertToWindow)
    int32_t  lw = 0, lh = 0;              // view logical size
    DpiScale s{};
    bool     is_ruler = false;
    int32_t  vw = 0, vh = 0;              // visual (swapchain) device size
    int32_t  other_w = 0, other_h = 0;    // the other source's device dims (budget)
    bool     reserve_other_pad = false;   // true when the other source is not yet harvested (reserve balanced X overscan)
    uint32_t vram_mb = 64u;
    int32_t  list_sx = kOvNoListSx;       // PWTrackListView scroll (>= 0); unset = legacy clamp to max(0, sx)
    bool     reversal = false;            // the horizontal pan direction flipped inside this gesture
};

struct OverscanPlan {
    int32_t  pad_l = 0, pad_r = 0, pad_t = 0, pad_b = 0;   // logical
    int32_t  ov_lw = 0, ov_lh = 0;                         // logical extent rendered
    int32_t  exp_w = 0, exp_h = 0;                         // expected device dims of the inflated offscreen
    int32_t  vp_w = 0, vp_h = 0;                           // viewport device dims
    uint32_t halvings = 0u;                                // budget shrinks applied
    bool any() const noexcept { return (pad_l | pad_r | pad_t | pad_b) != 0; }
};

inline OverscanPlan plan_dims(const OverscanInput& in, int32_t l, int32_t r, int32_t t, int32_t b) noexcept {
    OverscanPlan p{};
    p.pad_l = l; p.pad_r = r; p.pad_t = t; p.pad_b = b;
    p.ov_lw = in.lw + l + r;
    p.ov_lh = in.lh + t + b;
    p.exp_w = cache_extent(in.x0, in.x0 + p.ov_lw, in.s);
    p.exp_h = cache_extent(in.y0, in.y0 + p.ov_lh, in.s);
    p.vp_w  = cache_extent(in.x0, in.x0 + in.lw, in.s);
    p.vp_h  = cache_extent(in.y0, in.y0 + in.lh, in.s);
    return p;
}

// Direction-biased padding: ahead / behind of the most recent pan delta; symmetric when no direction is known yet,
// so the very first pan step either way is already covered, and balanced (kOvRevX each side) once the horizontal
// direction reversed inside the gesture. Never spoofs sx below CSP's own minimum (sx - list_sx, which is negative
// in the left margin) nor a negative sy, the ruler never pads vertically, the inflated offscreen stays inside
// harvest limits, and the VRAM plan (swapchain + Under + Compose + both sources + parity staging) stays within
// vram_mb: padding halves until it fits (0 = exact viewport, the lease is never refused by the plan itself).
inline OverscanPlan plan_overscan(const OverscanInput& in) noexcept {
    if (in.lw <= 0 || in.lh <= 0) return OverscanPlan{};
    const int32_t dsx = in.sx - in.prev_sx;
    const int32_t dsy = in.is_ruler ? 0 : (in.sy - in.prev_sy);
    int32_t l = 0, r = 0, t = 0, b = 0;
    if (dsx == 0 && dsy == 0) {
        l = r = kOvSymX;
        if (!in.is_ruler) t = b = kOvSymY;
    } else {
        if (dsx != 0) {
            if (in.reversal) { l = r = kOvRevX; }
            else { r = (dsx > 0) ? kOvAheadX : kOvBehindX; l = (dsx < 0) ? kOvAheadX : kOvBehindX; }
        }
        if (dsy != 0) { b = (dsy > 0) ? kOvAheadY : kOvBehindY; t = (dsy < 0) ? kOvAheadY : kOvBehindY; }
    }
    if (in.is_ruler) { t = 0; b = 0; }
    l = (std::min)(l, max_pad_left(in.sx, in.list_sx));
    t = (std::min)(t, (std::max)(0, in.sy));
    const uint64_t budget = static_cast<uint64_t>(in.vram_mb) * 1024ULL * 1024ULL;
    for (uint32_t k = 0; k < 32u; ++k) {
        OverscanPlan p = plan_dims(in, l, r, t, b);
        p.halvings = k;
        const bool tex_ok = p.exp_w > 0 && p.exp_h > 0 && p.exp_w <= kOvMaxTexW && p.exp_h <= kOvMaxTexH;
        const int32_t add_w = (p.exp_w > p.vp_w) ? (p.exp_w - p.vp_w) : 0;
        const int32_t eff_ow = in.reserve_other_pad ? (in.other_w + add_w) : in.other_w;
        const int32_t eff_oh = in.other_h;
        const uint64_t bytes = in.is_ruler ? vram_plan_bytes(in.vw, in.vh, eff_ow, eff_oh, p.exp_w, p.exp_h)
                                           : vram_plan_bytes(in.vw, in.vh, p.exp_w, p.exp_h, eff_ow, eff_oh);
        if ((tex_ok && bytes <= budget) || (l | r | t | b) == 0) return p;
        l /= 2; r /= 2; t /= 2; b /= 2;
    }
    return plan_dims(in, 0, 0, 0, 0);
}

// After CSP built the (inflated) offscreen: validates its actual device dims against the plan and returns the
// region it covers. CSP sizes an offscreen either as round(x1*s) - round(x0*s) or round(w*s) (Q5); the matching
// rule also gives the viewport extent. false = unexpected dims (unknown DPI mapping): the caller drops the
// oversized offscreen and falls back to a viewport-only harvest.
inline bool region_from_harvest(const OverscanPlan& p, const OverscanInput& in, int32_t actual_w, int32_t actual_h,
                                OverscanRegion& out) noexcept {
    out = OverscanRegion{};
    if (actual_w <= 0 || actual_h <= 0 || in.lw <= 0 || in.lh <= 0) return false;
    out.src_cw = actual_w;
    out.src_ch = actual_h;
    if (!p.any()) {
        out.base_sx = in.sx;
        out.base_sy = in.is_ruler ? 0 : in.sy;
        out.ov_lw = in.lw;
        out.ov_lh = in.lh;
        out.vp_cw = actual_w;
        out.vp_ch = actual_h;
        return true;
    }
    out.base_sx = in.sx - p.pad_l;
    out.base_sy = in.is_ruler ? 0 : (in.sy - p.pad_t);
    out.pad_l = p.pad_l;
    out.pad_t = p.pad_t;
    out.ov_lw = p.ov_lw;
    out.ov_lh = p.ov_lh;
    const bool cache_w = actual_w == cache_extent(in.x0, in.x0 + p.ov_lw, in.s);
    const bool cache_h = actual_h == cache_extent(in.y0, in.y0 + p.ov_lh, in.s);
    const bool blit_w  = actual_w == blit_extent(in.x0, in.x0 + p.ov_lw, in.s);
    const bool blit_h  = actual_h == blit_extent(in.y0, in.y0 + p.ov_lh, in.s);
    if (cache_w && cache_h) {
        out.vp_cw = cache_extent(in.x0, in.x0 + in.lw, in.s);
        out.vp_ch = cache_extent(in.y0, in.y0 + in.lh, in.s);
    } else if (blit_w && blit_h) {
        out.vp_cw = blit_extent(in.x0, in.x0 + in.lw, in.s);
        out.vp_ch = blit_extent(in.y0, in.y0 + in.lh, in.s);
    } else {
        out = OverscanRegion{};
        return false;
    }
    if (out.vp_cw <= 0 || out.vp_ch <= 0 || out.vp_cw > actual_w || out.vp_ch > actual_h) { out = OverscanRegion{}; return false; }
    return true;
}

// Shader sample window for the current scroll: off = dpi_round(cur - base), clamped inside the texture.
inline SrcWindow src_window(const OverscanRegion& r, int32_t cur_sx, int32_t cur_sy, DpiScale s, bool is_ruler) noexcept {
    SrcWindow w{};
    w.vp_w = r.vp_cw > 0 ? r.vp_cw : r.src_cw;
    w.vp_h = r.vp_ch > 0 ? r.vp_ch : r.src_ch;
    const int32_t max_x = (std::max)(0, r.src_cw - w.vp_w);
    const int32_t max_y = (std::max)(0, r.src_ch - w.vp_h);
    w.off_x = (std::min)((std::max)(0, dpi_round_i(cur_sx - r.base_sx, s)), max_x);
    w.off_y = is_ruler ? 0 : (std::min)((std::max)(0, dpi_round_i(cur_sy - r.base_sy, s)), max_y);
    return w;
}

// Device size of the visual estimated from a sample (pure; the overscan VRAM plan runs before geometry exists).
inline void visual_dims_estimate(const LiveSample& ls, int32_t& vw, int32_t& vh) noexcept {
    const RECT d = rc_intersect(rect_to_device(ls.rects.list, ls.dpi, CoordModel::Logical), ls.client);
    vw = rc_empty(d) ? 0 : (d.right - d.left);
    vh = rc_empty(d) ? 0 : (d.bottom - d.top);
}

// Everything a presented frame depends on. A frame is re-rendered + presented whenever this changes, so panning
// (sx / sy / source windows) always presents even when the playhead frame did not move (T3-5).
struct PresentKey {
    Geometry  g{};
    Cursor    cursor{};
    int32_t   ruler_sx = 0, body_sx = 0, body_sy = 0;
    double    fw = 0.0;
    SrcWindow ruler_win{}, body_win{};
    bool operator==(const PresentKey& o) const noexcept {
        return g == o.g && cursor == o.cursor && ruler_sx == o.ruler_sx && body_sx == o.body_sx && body_sy == o.body_sy &&
               fw == o.fw && ruler_win == o.ruler_win && body_win == o.body_win;
    }
};

// Theme signature over the colours the ruler / playhead read (0x06, 0x07, 0x0A, 0x4A, 0x4B, 0x4C).
inline uint32_t theme_signature(const uint32_t* rgb, size_t n) noexcept {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) { h ^= rgb[i]; h *= 16777619u; }
    return h;
}

// P0-4 (b): the former claim set is covered when every claim rect is inside the union of the blits seen.
inline bool claims_covered(const RectSet8& claims, const RECT* blits, size_t n_blits) noexcept {
    for (uint8_t i = 0; i < claims.n; ++i) {
        // subtract_rects returns {from} on > 8 fragments: conservatively "not covered" (the watchdog finishes).
        if (subtract_rects(claims.r[i], blits, n_blits).n != 0) return false;
    }
    return true;
}

} // namespace csp_turbo::tlg
