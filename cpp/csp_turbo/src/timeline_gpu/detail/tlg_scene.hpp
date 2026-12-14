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
    const int32_t x0 = frame_to_px(c.frame, rk.fw) - rk.sx;
    const int32_t x1 = frame_to_px(c.frame + 1.0, rk.fw) - rk.sx;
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

// Everything the renderer needs for one frame, in VISUAL-LOCAL device pixels (visual.left/top = 0,0).
struct FrameDesc {
    int32_t  w = 0, h = 0;
    RectSet8 claims{};
    RECT     ruler_dst{}; int32_t ruler_cw = 0, ruler_ch = 0;
    RECT     body_dst{};  int32_t body_cw = 0,  body_ch = 0;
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
    f.ph = ph_client;
    f.ph.band_x0 += ox; f.ph.band_x1 += ox; f.ph.line_x0 += ox; f.ph.line_x1 += ox;
    f.ph.y0 += oy; f.ph.y1 += oy;
    f.loop = loop_client;
    for (uint8_t i = 0; i < f.loop.n; ++i) f.loop.p[i].rc = rc_offset(f.loop.p[i].rc, ox, oy);
    f.loop.clip = rc_offset(f.loop.clip, ox, oy);
    f.clear_rgb = clear_rgb;
    return f;
}

// VRAM plan (P1-16): swapchain (2 buffers) + Body + Ruler + Under + Compose + 16-row parity staging.
// No atlases in PR 2. Over budget -> Stock, never a partial render.
inline constexpr uint32_t kSwapBuffers   = 2u;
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
