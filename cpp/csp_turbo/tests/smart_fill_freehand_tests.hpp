#pragma once

// ============================================================================
// Smart Fill: free-draw gap dam line (--smart-fill-freehand)
// ============================================================================
// F1  two-point parity with the straight dam          F12 session history carries the polyline
// F2  watertight on synthetic shapes (8-step check)   F13 dry run accepts a dam lying mostly on ink
// F3  4-connected supercover chain                    F14 dry run rejects strokes that seal nothing
// F4  seal_added == 0 on sane strokes                 F15 drag capture (spacing, cap, source latch)
// F5  zero near-side solid bite                       F16 release-time finalize (straight, RDP, spur)
// F6  round join at convex joints                     F17 setting off / mid-drag toggle / feature off
// F7  AA accuracy against an exact reference          F18 every cancel path clears the capture
// F8  joint area function                             F19 overlay draws the curve; legacy call unchanged
// F9  end-to-end fill through a curved opening        F20 INI round-trip, ABI, panel row
// F10 side vote on C / U / S dams + self-check flip   F21 timing (asserted with bench only)
// F11 Far-Side Flip on curved dams                    F22 fuzz: 2000 random polylines

#include "config_and_stats.hpp"
#include "csp_smart_fill.hpp"
#include "smart_fill_interactive.hpp"
#include "turbo_features_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace smart_fill_freehand_tests {

using namespace csp_turbo;
using Pts = std::vector<SmartFillDamPt>;

constexpr double kPi = 3.14159265358979323846;

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    uint64_t u64() noexcept { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
    double uni() noexcept { return static_cast<double>(u64() >> 11) * (1.0 / 9007199254740992.0); }
    double range(double a, double b) noexcept { return a + (b - a) * uni(); }
    int irange(int a, int b) noexcept { return a + static_cast<int>(u64() % static_cast<uint64_t>(b - a + 1)); }
};

// ---------------------------------------------------------------------------
// Dam map helpers
// ---------------------------------------------------------------------------
struct DamMap {
    int32_t x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<uint8_t> v;
    bool dup = false;
    bool oob = false;
    void build(const std::vector<SmartFillPixelCoord>& cells, int32_t bx0, int32_t by0, int32_t bx1, int32_t by1) {
        x0 = bx0; y0 = by0; w = bx1 - bx0; h = by1 - by0;
        v.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
        dup = false; oob = false;
        for (const auto& c : cells) {
            if (c.x < x0 || c.y < y0 || c.x >= x0 + w || c.y >= y0 + h) { oob = true; continue; }
            uint8_t& s = v[static_cast<size_t>(c.y - y0) * static_cast<size_t>(w) + static_cast<size_t>(c.x - x0)];
            if (s != 0u) dup = true;
            s = (c.mode == 0u) ? 1u : c.mode;
        }
    }
    uint8_t at(int32_t x, int32_t y) const noexcept {
        if (x < x0 || y < y0 || x >= x0 + w || y >= y0 + h) return 0u;
        return v[static_cast<size_t>(y - y0) * static_cast<size_t>(w) + static_cast<size_t>(x - x0)];
    }
    bool barrier(int32_t x, int32_t y) const noexcept { const uint8_t m = at(x, y); return m == 1u || m >= 3u; }
};

inline bool cells_equal(const std::vector<SmartFillPixelCoord>& a, const std::vector<SmartFillPixelCoord>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].mode != b[i].mode) return false;
    return true;
}

inline double orient2(double ax, double ay, double bx, double by, double cx, double cy) noexcept {
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

// Closed segment intersection (touching counts).
inline bool seg_intersect(double ax, double ay, double bx, double by,
                          double cx, double cy, double dx, double dy) noexcept {
    const double o1 = orient2(ax, ay, bx, by, cx, cy);
    const double o2 = orient2(ax, ay, bx, by, dx, dy);
    const double o3 = orient2(cx, cy, dx, dy, ax, ay);
    const double o4 = orient2(cx, cy, dx, dy, bx, by);
    if (((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0)) && ((o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0))) return true;
    auto on_seg = [](double px, double py, double qx, double qy, double rx, double ry) {
        return std::min(px, qx) - 1e-12 <= rx && rx <= std::max(px, qx) + 1e-12 &&
               std::min(py, qy) - 1e-12 <= ry && ry <= std::max(py, qy) + 1e-12;
    };
    if (o1 == 0 && on_seg(ax, ay, bx, by, cx, cy)) return true;
    if (o2 == 0 && on_seg(ax, ay, bx, by, dx, dy)) return true;
    if (o3 == 0 && on_seg(cx, cy, dx, dy, ax, ay)) return true;
    if (o4 == 0 && on_seg(cx, cy, dx, dy, bx, by)) return true;
    return false;
}

// P1 check: number of 8-steps between two non-barrier pixels that cross the polyline (the step meets the curve
// and its two pixel centres lie on different sides of it). Steps that only touch a vertex from one side are fine.
inline uint64_t count_crossing_steps(const DamMap& m, const Pts& p) {
    uint64_t bad = 0ULL;
    static const int kNb[4][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { -1, 1 } };
    std::vector<int8_t> side(m.v.size(), 0);
    auto side_of = [&](int32_t x, int32_t y) -> int {
        if (x < m.x0 || y < m.y0 || x >= m.x0 + m.w || y >= m.y0 + m.h) {
            return smart_fill_polyline_side(p.data(), p.size(), x + 0.5, y + 0.5).sign;
        }
        int8_t& s = side[static_cast<size_t>(y - m.y0) * static_cast<size_t>(m.w) + static_cast<size_t>(x - m.x0)];
        if (s == 0) s = static_cast<int8_t>(smart_fill_polyline_side(p.data(), p.size(), x + 0.5, y + 0.5).sign);
        return s;
    };
    for (size_t j = 0; j + 1 < p.size(); ++j) {
        const double ax = p[j].x, ay = p[j].y, bx = p[j + 1].x, by = p[j + 1].y;
        const int32_t xa = static_cast<int32_t>(std::floor(std::min(ax, bx))) - 2;
        const int32_t xb = static_cast<int32_t>(std::floor(std::max(ax, bx))) + 2;
        const int32_t ya = static_cast<int32_t>(std::floor(std::min(ay, by))) - 2;
        const int32_t yb = static_cast<int32_t>(std::floor(std::max(ay, by))) + 2;
        for (int32_t y = ya; y <= yb; ++y) {
            for (int32_t x = xa; x <= xb; ++x) {
                if (m.barrier(x, y)) continue;
                if (sf_poly_detail::point_seg_dist(x + 0.5, y + 0.5, ax, ay, bx, by) > 2.0) continue;
                for (const auto& nb : kNb) {
                    const int32_t qx = x + nb[0], qy = y + nb[1];
                    if (m.barrier(qx, qy)) continue;
                    if (!seg_intersect(x + 0.5, y + 0.5, qx + 0.5, qy + 0.5, ax, ay, bx, by)) continue;
                    if (side_of(x, y) != side_of(qx, qy)) ++bad;
                }
            }
        }
    }
    return bad;
}

// F3: every pixel the polyline crosses is a barrier, and those pixels form one 4-connected barrier component.
inline bool supercover_chain_ok(const DamMap& m, const Pts& p, int32_t* missing_out = nullptr) {
    std::vector<std::pair<int32_t, int32_t>> sc;
    int32_t missing = 0;
    for (size_t j = 0; j + 1 < p.size(); ++j) {
        const double ax = p[j].x, ay = p[j].y, bx = p[j + 1].x, by = p[j + 1].y;
        const int32_t xa = static_cast<int32_t>(std::floor(std::min(ax, bx))) - 1;
        const int32_t xb = static_cast<int32_t>(std::floor(std::max(ax, bx))) + 1;
        const int32_t ya = static_cast<int32_t>(std::floor(std::min(ay, by))) - 1;
        const int32_t yb = static_cast<int32_t>(std::floor(std::max(ay, by))) + 1;
        for (int32_t y = ya; y <= yb; ++y)
            for (int32_t x = xa; x <= xb; ++x)
                if (sf_poly_detail::segment_hits_open_square(ax, ay, bx, by, x, y)) {
                    if (!m.barrier(x, y)) ++missing;
                    sc.emplace_back(x, y);
                }
    }
    if (missing_out) *missing_out = missing;
    if (missing != 0) return false;
    if (sc.empty()) return true;
    std::vector<uint8_t> seen(m.v.size(), 0u);
    std::vector<std::pair<int32_t, int32_t>> q;
    auto idx = [&](int32_t x, int32_t y) { return static_cast<size_t>(y - m.y0) * static_cast<size_t>(m.w) + static_cast<size_t>(x - m.x0); };
    q.push_back(sc[0]);
    seen[idx(sc[0].first, sc[0].second)] = 1u;
    for (size_t h = 0; h < q.size(); ++h) {
        const auto [x, y] = q[h];
        static const int kD[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        for (const auto& d : kD) {
            const int32_t nx = x + d[0], ny = y + d[1];
            if (!m.barrier(nx, ny)) continue;
            const size_t k = idx(nx, ny);
            if (seen[k]) continue;
            seen[k] = 1u;
            q.emplace_back(nx, ny);
        }
    }
    for (const auto& c : sc) if (!seen[idx(c.first, c.second)]) return false;
    return true;
}

// Exact-per-row reference for the near-side area of a pixel (nearest-feature sign). Rows are split exactly at the
// curve; integrate across the steep axis (pass the transposed polyline with -sigma for flat curves).
inline double ref_near_area(const Pts& P, int sigma, int32_t x, int32_t y, int rows = 48) {
    const size_t n = P.size();
    double total = 0.0;
    std::vector<double> xs;
    for (int r = 0; r < rows; ++r) {
        const double yy = y + (r + 0.5) / rows;
        xs.clear();
        xs.push_back(x);
        xs.push_back(x + 1.0);
        for (size_t j = 0; j + 1 < n; ++j) {
            double ax = P[j].x, ay = P[j].y, bx = P[j + 1].x, by = P[j + 1].y;
            const double len = std::hypot(bx - ax, by - ay);
            if (len < 1e-9) continue;
            const double ux = (bx - ax) / len, uy = (by - ay) / len;
            if (j == 0)          { ax -= ux * 4.0; ay -= uy * 4.0; }
            if (j + 2 == n)      { bx += ux * 4.0; by += uy * 4.0; }
            if ((ay - yy) * (by - yy) > 0.0 || ay == by) continue;
            const double xi = ax + (bx - ax) * (yy - ay) / (by - ay);
            if (xi > x && xi < x + 1.0) xs.push_back(xi);
        }
        std::sort(xs.begin(), xs.end());
        for (size_t k = 0; k + 1 < xs.size(); ++k) {
            const double a = xs[k], b = xs[k + 1];
            if (b - a <= 1e-12) continue;
            // Split each piece in 4 so a nearest-feature bisector inside it costs at most a quarter piece.
            for (int q = 0; q < 4; ++q) {
                const double qa = a + (b - a) * q / 4.0, qb = a + (b - a) * (q + 1) / 4.0;
                const SmartFillPolySide sd = smart_fill_polyline_side(P.data(), n, 0.5 * (qa + qb), yy);
                if (sd.sign * sigma < 0) total += (qb - qa);
            }
        }
    }
    return total / rows;
}

// ---------------------------------------------------------------------------
// Synthetic shapes
// ---------------------------------------------------------------------------
inline Pts shape_v(double cx, double cy, double turn_deg, double arm) {
    const double t = turn_deg * kPi / 180.0;
    return { { cx - arm, cy }, { cx, cy }, { cx + arm * std::cos(t), cy + arm * std::sin(t) } };
}
inline Pts shape_arc(double cx, double cy, double r, double a0_deg, double a1_deg, double step_deg) {
    Pts p;
    const int n = static_cast<int>(std::ceil(std::fabs(a1_deg - a0_deg) / step_deg));
    for (int i = 0; i <= n; ++i) {
        const double a = (a0_deg + (a1_deg - a0_deg) * i / n) * kPi / 180.0;
        p.push_back({ cx + r * std::cos(a), cy + r * std::sin(a) });
    }
    return p;
}
inline Pts shape_s(double cx, double cy, double amp, double len, int n) {
    Pts p;
    for (int i = 0; i <= n; ++i) {
        const double x = -0.5 * len + len * i / n;
        p.push_back({ cx + x, cy + amp * std::sin(2.0 * kPi * x / len) });
    }
    return p;
}
inline Pts shape_hairpin(double cx, double cy, double arm) {
    return shape_v(cx, cy, 170.0, arm);
}
inline Pts shape_u(double cx, double cy, double half_w, double depth) {
    Pts p;
    p.push_back({ cx - half_w, cy - depth });
    for (int i = 0; i <= 12; ++i) {
        const double a = kPi - kPi * i / 12.0;
        p.push_back({ cx + half_w * std::cos(a), cy + half_w * std::sin(a) });
    }
    p.push_back({ cx + half_w, cy - depth });
    return p;
}
inline Pts shape_spiral(double cx, double cy, double r0, double gap, double turns) {
    Pts p;
    const int n = static_cast<int>(turns * 36.0);
    for (int i = 0; i <= n; ++i) {
        const double a = 2.0 * kPi * turns * i / n;
        const double r = r0 + gap * a / (2.0 * kPi);
        p.push_back({ cx + r * std::cos(a), cy + r * std::sin(a) });
    }
    return p;
}
inline Pts shape_fig8(double cx, double cy, double a) {
    Pts p;
    for (int i = 0; i <= 48; ++i) {
        const double t = -0.45 * kPi + 1.9 * kPi * i / 48.0;
        const double d = 1.0 + std::sin(t) * std::sin(t);
        p.push_back({ cx + a * std::cos(t) / d, cy + a * std::sin(t) * std::cos(t) / d });
    }
    return p;
}
inline Pts shape_zigzag(double cx, double cy, int n) {
    Pts p;
    for (int i = 0; i <= n; ++i) p.push_back({ cx - n + 2.0 * i, cy + ((i & 1) ? 1.0 : -1.0) });
    return p;
}

struct NamedShape { const char* name; Pts pts; bool self_crossing; };

inline std::vector<NamedShape> synthetic_shapes(double ox, double oy, bool lattice) {
    std::vector<NamedShape> s;
    const double c = 64.0;
    s.push_back({ "v30", shape_v(c + ox, c + oy, 30.0, 30.0), false });
    s.push_back({ "v90", shape_v(c + ox, c + oy, 90.0, 30.0), false });
    s.push_back({ "v150", shape_v(c + ox, c + oy, 150.0, 30.0), false });
    s.push_back({ "v-30", shape_v(c + ox, c + oy, -30.0, 30.0), false });
    s.push_back({ "v-90", shape_v(c + ox, c + oy, -90.0, 30.0), false });
    s.push_back({ "v-150", shape_v(c + ox, c + oy, -150.0, 30.0), false });
    s.push_back({ "c_arc", shape_arc(c + ox, c + oy, 30.0, 30.0, 330.0, 10.0), false });
    s.push_back({ "s_curve", shape_s(c + ox, c + oy, 12.0, 90.0, 30), false });
    s.push_back({ "hairpin170", shape_hairpin(c + ox, c + oy, 40.0), false });
    s.push_back({ "spiral175", shape_spiral(c + ox, c + oy, 6.0, 12.0, 1.75), false });
    s.push_back({ "fig8", shape_fig8(c + ox, c + oy, 40.0), true });
    s.push_back({ "zigzag2", shape_zigzag(c + ox, c + oy, 24), false });
    if (lattice) {
        for (auto& sh : s) for (auto& q : sh.pts) { q.x = std::round(q.x); q.y = std::round(q.y); }
        for (auto& sh : s) {
            Pts d;
            for (const auto& q : sh.pts) if (d.empty() || d.back().x != q.x || d.back().y != q.y) d.push_back(q);
            sh.pts.swap(d);
        }
    }
    return s;
}

// ---------------------------------------------------------------------------
// End-to-end scene helpers (real Smart Fill engine on a cached snapshot)
// ---------------------------------------------------------------------------
struct Scene {
    int32_t W = 0, H = 0;
    std::vector<sf::fill::smart::Rgba8> img;
    void init(int32_t w, int32_t h) { W = w; H = h; img.assign(static_cast<size_t>(w) * h, sf::fill::smart::Rgba8{ 0, 0, 0, 0 }); }
    void ink(int32_t x, int32_t y) { if (x >= 0 && y >= 0 && x < W && y < H) img[static_cast<size_t>(y) * W + x] = sf::fill::smart::Rgba8{ 15, 15, 20, 255 }; }
    void rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) { for (int32_t y = y0; y <= y1; ++y) for (int32_t x = x0; x <= x1; ++x) ink(x, y); }
    bool is_ink(int32_t x, int32_t y) const { return img[static_cast<size_t>(y) * W + x].a != 0u; }
};

inline void fill_snapshot(CachedSnapshotTileSource& src, const Scene& sc) {
    using namespace sf::fill::smart;
    src.reset(sc.W, sc.H, false);
    const int32_t ts = 256;
    for (int32_t ty = 0; ty < sc.H; ty += ts) {
        const int32_t th = std::min(ts, sc.H - ty);
        for (int32_t tx = 0; tx < sc.W; tx += ts) {
            const int32_t tw = std::min(ts, sc.W - tx);
            ImageRgba8 tile{ tw, th, std::vector<Rgba8>(static_cast<size_t>(tw) * th) };
            for (int32_t y = 0; y < th; ++y) {
                std::memcpy(tile.pixels.data() + static_cast<size_t>(y) * tw,
                            sc.img.data() + static_cast<size_t>(ty + y) * sc.W + tx,
                            static_cast<size_t>(tw) * sizeof(Rgba8));
            }
            src.put_input_tile(tx, ty, std::move(tile));
        }
    }
}

inline sf::fill::smart::SmartFillOptions scene_opts() {
    sf::fill::smart::SmartFillOptions opts{};
    opts.mode      = sf::fill::smart::SmartFillMode::SameTransparent;
    opts.fillColor = sf::fill::smart::Rgb8{ 0, 180, 255 };
    opts.opacity   = 1.0;
    opts.gap       = 3;
    opts.tileSize  = 256;
    return opts;
}

struct NullSink final : sf::fill::smart::SmartTileSink {
    bool wantsComposite() const noexcept override { return false; }
    sf::Result<void> writeTile(int32_t, int32_t, const sf::fill::smart::ImageRgba8&,
                               std::span<const double>, std::span<const double>, std::span<const double>) override { return {}; }
};

// Starts a live (headless) bridge session for a single-click fill at (sx, sy).
inline bool make_session(CspSmartFillBridge& br, const Scene& sc, int32_t sx, int32_t sy, const TurboConfigExt& ext) {
    using namespace sf::fill::smart;
    auto snap = std::make_unique<CachedSnapshotTileSource>();
    fill_snapshot(*snap, sc);
    const SmartFillOptions opts = scene_opts();
    SmartFillTrace tr{};
    tr.deferBfs = true;
    NullSink ns;
    const auto r = runSmartFillTiled(*snap, ns, sx, sy, opts, nullptr, &tr, nullptr);
    if (!r.ok()) return false;
    br.test_begin_pending_session(PWRect{ 0, 0, sc.W, sc.H }, opts, SmartFillMode::Below, std::move(snap), 120);
    br.test_append_pending_pocket(sx, sy, std::move(tr));
    return br.test_activate_pending_sync(ext);
}

// Synthetic leak trace: everything reached with 4-connected BFS distance from the seed, except x >= unreached_x.
inline bool make_synthetic_session(CspSmartFillBridge& br, int32_t W, int32_t H, int32_t sx, int32_t sy,
                                   int32_t unreached_x, const TurboConfigExt& ext) {
    using namespace sf::fill::smart;
    SmartFillTrace tr{};
    tr.width = W; tr.height = H;
    tr.bfsDist.assign(static_cast<size_t>(W) * H, SmartFillTrace::kUnreached);
    for (int32_t y = 0; y < H; ++y)
        for (int32_t x = 0; x < W && x < unreached_x; ++x)
            tr.bfsDist[static_cast<size_t>(y) * W + x] = static_cast<uint32_t>(std::abs(x - sx) + std::abs(y - sy));
    auto snap = std::make_unique<CachedSnapshotTileSource>();
    snap->reset(W, H, false);
    br.test_begin_pending_session(PWRect{ 0, 0, W, H }, scene_opts(), SmartFillMode::Below, std::move(snap), 120);
    br.test_append_pending_pocket(sx, sy, std::move(tr));
    return br.test_activate_pending_sync(ext);
}

// Exact 8-bit alpha of a fill with virtual ops (Below or SameTransparent), as the CSP commit would paint it.
inline std::vector<uint8_t> run_alpha_mask(const Scene& sc, int32_t sx, int32_t sy, sf::fill::smart::SmartFillMode mode,
                                           const std::vector<SmartFillVirtualOp>& ops) {
    using namespace sf::fill::smart;
    CachedSnapshotTileSource src;
    fill_snapshot(src, sc);
    src.overrides().rebuild_from_ops(ops, 0, 0);
    struct MaskSink final : public SmartTileSink {
        int32_t W = 0, H = 0;
        SmartFillMode mode = SmartFillMode::Below;
        std::vector<uint8_t> alpha;
        [[nodiscard]] bool wantsComposite() const noexcept override { return false; }
        sf::Result<void> writeTile(int32_t tx, int32_t ty, const ImageRgba8& px, std::span<const double> wF,
                                   std::span<const double> aInkF, std::span<const double> cov) override {
            const int32_t tw = px.width, th = px.height;
            const size_t n = static_cast<size_t>(tw) * static_cast<size_t>(th);
            std::vector<uint8_t> ta;
            if (mode == SmartFillMode::Below && cov.size() == n) {
                ta.resize(n);
                for (size_t i = 0; i < n; ++i)
                    ta[i] = static_cast<uint8_t>(std::clamp<long>(std::lround(std::clamp(cov[i], 0.0, 1.0) * 255.0), 0L, 255L));
            } else if (wF.size() == n && aInkF.size() == n && cov.size() == n) {
                ta = computeLockAlphaAmounts(wF, aInkF, cov, mode, 1.0);
            } else {
                return {};
            }
            for (int32_t y = 0; y < th; ++y)
                std::memcpy(alpha.data() + static_cast<size_t>(ty + y) * W + tx, ta.data() + static_cast<size_t>(y) * tw,
                            static_cast<size_t>(tw));
            return {};
        }
    };
    MaskSink sink;
    sink.W = sc.W; sink.H = sc.H; sink.mode = mode;
    sink.alpha.assign(static_cast<size_t>(sc.W) * sc.H, 0u);
    SmartFillOptions opts = scene_opts();
    opts.mode = mode;
    SmartFillTrace tr{};
    (void)runSmartFillTiled(src, sink, sx, sy, opts, nullptr, &tr, nullptr);
    return sink.alpha;
}

// Box whose top wall is an arc bulging INTO the box (centre C above), with a ~60 px opening at the bottom of the arc.
constexpr double kArcCx = 120.0, kArcCy = 0.0, kArcR = 90.0;
inline Scene arc_gap_scene() {
    Scene sc;
    sc.init(240, 240);
    for (int32_t y = 0; y < sc.H; ++y) {
        for (int32_t x = 40; x <= 200; ++x) {
            const double dx = x + 0.5 - kArcCx, dy = y + 0.5 - kArcCy;
            const double r = std::hypot(dx, dy);
            if (std::fabs(r - kArcR) > 1.5) continue;
            const double a = std::atan2(dy, dx) * 180.0 / kPi;   // screen angle, y down
            if (a > 70.0 && a < 110.0) continue;                  // the opening
            sc.ink(x, y);
        }
    }
    sc.rect(40, 40, 42, 200);
    sc.rect(198, 40, 200, 200);
    sc.rect(40, 198, 200, 200);
    return sc;
}
inline Pts arc_dam_pts() { return shape_arc(kArcCx, kArcCy, kArcR, 60.0, 120.0, 4.0); }

// Wall with a gap over a small room: a long dam lying mostly on ink seals a ~400 px pocket.
inline Scene wall_room_scene() {
    Scene sc;
    sc.init(300, 200);
    sc.rect(10, 10, 289, 12); sc.rect(10, 187, 289, 189); sc.rect(10, 10, 12, 189); sc.rect(287, 10, 289, 189);
    sc.rect(10, 98, 239, 102); sc.rect(260, 98, 289, 102);     // dividing wall, gap x = 240..259
    sc.rect(236, 98, 238, 124); sc.rect(261, 98, 263, 124); sc.rect(236, 122, 263, 124);   // room under the gap
    return sc;
}
inline Pts wall_room_dam_pts() {
    Pts p;
    for (int x = 20; x <= 274; x += 3) p.push_back({ x + 0.25, 100.0 + 2.0 * std::sin(x / 6.0) });
    return p;
}

// ---------------------------------------------------------------------------
static int run_smart_fill_freehand_tests(bool bench = false) {
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) { std::printf("  [FAIL] SmartFillFreehand: %s\n", msg); ++fails; }
    };
    std::printf("=== Smart Fill free-draw gap dam (--smart-fill-freehand) ===\n");
    const int32_t BX0 = 0, BY0 = 0, BX1 = 160, BY1 = 160;

    // ---- F1 two-point parity ----
    {
        Rng rng(0xF1F1ULL);
        bool ok = true;
        for (int ai = 0; ai < 12; ++ai) {
            const double a = ai * kPi / 6.0 + 0.1;
            for (int oi = 0; oi < 3; ++oi) {
                const double ox = (oi == 0) ? 0.0 : (oi == 1 ? 0.5 : rng.uni());
                const double oy = (oi == 0) ? 0.0 : (oi == 1 ? 0.5 : rng.uni());
                const Pts p = { { 80.0 + ox, 80.0 + oy }, { 80.0 + ox + 37.0 * std::cos(a), 80.0 + oy + 37.0 * std::sin(a) } };
                for (int sg : { +1, -1 }) {
                    const double len = std::hypot(p[1].x - p[0].x, p[1].y - p[0].y);
                    const double mx = -(p[1].y - p[0].y) / len, my = (p[1].x - p[0].x) / len;
                    const auto a1 = smart_fill_centerline_polyline_dam_cells(p.data(), 2, sg, 2.6, 1.0, BX0, BY0, BX1, BY1);
                    const auto a2 = smart_fill_centerline_dam_cells(p[0].x, p[0].y, p[1].x, p[1].y, sg * mx, sg * my, 2.6, 1.0, BX0, BY0, BX1, BY1);
                    if (a1.size() != a2.size()) { ok = false; continue; }
                    for (size_t i = 0; i < a1.size(); ++i)
                        if (a1[i].x != a2[i].x || a1[i].y != a2[i].y || a1[i].mode != a2[i].mode) ok = false;
                }
            }
        }
        chk(ok, "F1 two-point polyline equals the straight dam (cells and modes)");
    }

    // ---- F2-F7 synthetic shapes ----
    {
        uint64_t crossings = 0, chain_bad = 0, seal_bad = 0, bite_bad = 0, round_bad = 0, aa_bad = 0, aa_checked = 0;
        uint64_t aa_loose_bad = 0, aa_loose_checked = 0, dup_bad = 0;
        double aa_worst = 0.0, aa_loose_worst = 0.0;
        const char* first_fail = nullptr;
        const double offs[4][2] = { { 0.0, 0.0 }, { 0.5, 0.5 }, { 0.27, 0.61 }, { 0.83, 0.12 } };
        for (int lat = 0; lat < 2; ++lat) {
            for (int oi = 0; oi < (lat ? 1 : 4); ++oi) {
                const auto shapes = synthetic_shapes(offs[oi][0], offs[oi][1], lat != 0);
                for (const auto& sh : shapes) {
                    for (int sg : { +1, -1 }) {
                        SmartFillPolyDamStats st{};
                        const auto cells = smart_fill_centerline_polyline_dam_cells(sh.pts.data(), sh.pts.size(), sg, 2.6, 1.0,
                                                                                    BX0, BY0, BX1, BY1, &st);
                        DamMap m;
                        m.build(cells, BX0, BY0, BX1, BY1);
                        if (m.dup || m.oob) ++dup_bad;
                        const uint64_t cr = count_crossing_steps(m, sh.pts);
                        crossings += cr;
                        if (cr && !first_fail) first_fail = sh.name;
                        if (!supercover_chain_ok(m, sh.pts)) { ++chain_bad; if (!first_fail) first_fail = sh.name; }
                        if (sh.self_crossing) continue;
                        if (st.seal_added != 0u || st.flank_added != 0u) {
                            ++seal_bad;
                            std::printf("  [INFO] F4 %s lat=%d off=%d sg=%d seal_added=%u flank_added=%u\n",
                                        sh.name, lat, oi, sg, st.seal_added, st.flank_added);
                        }
                        // Polyline geometry for F5-F7
                        const Pts& P = sh.pts;
                        const size_t n = P.size();
                        Pts PT;
                        for (const auto& q : P) PT.push_back({ q.y, q.x });
                        for (const auto& c : cells) {
                            const double cx = c.x + 0.5, cy = c.y + 0.5;
                            int hits = 0;
                            std::vector<size_t> hit_idx;
                            for (size_t j = 0; j + 1 < n; ++j) {
                                double ax = P[j].x, ay = P[j].y, bx = P[j + 1].x, by = P[j + 1].y;
                                const double len = std::hypot(bx - ax, by - ay);
                                if (len < 1e-9) continue;
                                const double ux = (bx - ax) / len, uy = (by - ay) / len;
                                if (j == 0)     { ax -= 0.5 * ux; ay -= 0.5 * uy; }
                                if (j + 2 == n) { bx += 0.5 * ux; by += 0.5 * uy; }
                                if (sf_poly_detail::segment_hits_open_square(ax, ay, bx, by, c.x, c.y)) { ++hits; hit_idx.push_back(j); }
                            }
                            const SmartFillPolySide sd = smart_fill_polyline_side(P.data(), n, cx, cy);
                            // F5: a solid cell no segment enters has its centre on the far side.
                            // A tail cell whose centre lies exactly on an end segment's line extension straddles it
                            // (d == 0 counts as far, the straight dam's tail rule); skip that tie.
                            bool on_end_line = false;
                            if (sd.arc <= 1e-9 || sd.arc >= smart_fill_polyline_length(P.data(), n) - 1e-9) {
                                const size_t j = (sd.arc <= 1e-9) ? 0u : n - 2u;
                                const double lx = P[j + 1].x - P[j].x, ly = P[j + 1].y - P[j].y;
                                const double ll = std::hypot(lx, ly);
                                on_end_line = ll > 1e-9 && std::fabs((lx * (cy - P[j].y) - ly * (cx - P[j].x)) / ll) < 1e-9;
                            }
                            if (c.mode == 1u && hits == 0 && sd.sign * sg < 0 && !on_end_line) {
                                ++bite_bad;
                                if (bite_bad <= 3) std::printf("  [INFO] F5 %s sg=%d solid near-side cell (%d,%d)\n", sh.name, sg, c.x, c.y);
                            }
                            // F7: AA accuracy
                            if (c.mode >= 3u) {
                                const double got = (c.mode - 2.0) / 253.0;
                                bool flat = false;
                                if (!hit_idx.empty()) {
                                    const size_t j0 = hit_idx[0];
                                    flat = std::fabs(P[j0 + 1].x - P[j0].x) > std::fabs(P[j0 + 1].y - P[j0].y);
                                }
                                const double ref = flat ? ref_near_area(PT, -sg, c.y, c.x) : ref_near_area(P, sg, c.x, c.y);
                                bool exact = (hits == 1) || (hits == 2 && hit_idx[1] == hit_idx[0] + 1);
                                int near_vertices = 0;
                                size_t near_k = SIZE_MAX;
                                for (size_t k = 0; k < n; ++k) {
                                    if (std::hypot(cx - P[k].x, cy - P[k].y) <= 2.5) { ++near_vertices; near_k = k; }
                                }
                                if (near_vertices > 1) exact = false;
                                if (exact && near_vertices == 1) {
                                    const bool endpoint_of_hit = std::any_of(hit_idx.begin(), hit_idx.end(),
                                        [&](size_t j) { return near_k == j || near_k == j + 1; });
                                    if (!endpoint_of_hit) exact = false;
                                    if (near_k > 0 && near_k + 1 < n) {
                                        if (std::hypot(P[near_k].x - P[near_k - 1].x, P[near_k].y - P[near_k - 1].y) < 1.5 ||
                                            std::hypot(P[near_k + 1].x - P[near_k].x, P[near_k + 1].y - P[near_k].y) < 1.5) exact = false;
                                    }
                                }
                                if (exact) {
                                    // No other part of the curve within reach of the pixel.
                                    for (size_t j = 0; j + 1 < n && exact; ++j) {
                                        const bool adj = std::find(hit_idx.begin(), hit_idx.end(), j) != hit_idx.end() ||
                                                         (near_k != SIZE_MAX && (j + 1 == near_k || j == near_k));
                                        if (adj) continue;
                                        if (sf_poly_detail::point_seg_dist(cx, cy, P[j].x, P[j].y, P[j + 1].x, P[j + 1].y) < 2.2) exact = false;
                                    }
                                }
                                const double err = std::fabs(got - ref);
                                if (exact) {
                                    ++aa_checked;
                                    aa_worst = std::max(aa_worst, err);
                                    if (err > 1.0 / 253.0 + 1e-4) {
                                        ++aa_bad;
                                        if (aa_bad <= 3) std::printf("  [INFO] F7 %s sg=%d (%d,%d) mode=%u got=%.4f ref=%.4f hits=%d\n",
                                                                     sh.name, sg, c.x, c.y, c.mode, got, ref, hits);
                                    }
                                } else {
                                    ++aa_loose_checked;
                                    aa_loose_worst = std::max(aa_loose_worst, err);
                                    if (err > 1.0 / 32.0) ++aa_loose_bad;
                                }
                            }
                        }
                        // F6: round join at convex joints (V shapes).
                        if (n == 3) {
                            const double ux0 = (P[1].x - P[0].x), uy0 = (P[1].y - P[0].y);
                            const double ux1 = (P[2].x - P[1].x), uy1 = (P[2].y - P[1].y);
                            const double turn = ux0 * uy1 - uy0 * ux1;
                            if (sg * turn < 0.0) {
                                const double S0 = std::hypot(ux0, uy0);
                                for (int32_t y = static_cast<int32_t>(P[1].y) - 4; y <= static_cast<int32_t>(P[1].y) + 4; ++y) {
                                    for (int32_t x = static_cast<int32_t>(P[1].x) - 4; x <= static_cast<int32_t>(P[1].x) + 4; ++x) {
                                        const double qx = x + 0.5, qy = y + 0.5;
                                        const SmartFillPolySide s2 = smart_fill_polyline_side(P.data(), n, qx, qy);
                                        if (std::fabs(s2.arc - S0) > 1e-9 || s2.dist > 2.6 || s2.dist < 0.75) continue;
                                        const double t0 = (qx - P[1].x) * ux0 + (qy - P[1].y) * uy0;
                                        const double t1 = (qx - P[1].x) * ux1 + (qy - P[1].y) * uy1;
                                        if (!(t0 > 0.0 && t1 < 0.0)) continue;   // strictly inside the vertex normal cone
                                        if (m.at(x, y) != 1u) {
                                            ++round_bad;
                                            if (round_bad <= 3) std::printf("  [INFO] F6 %s sg=%d (%d,%d) mode=%u\n", sh.name, sg, x, y, m.at(x, y));
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (crossings || chain_bad) std::printf("  [INFO] F2/F3 first failing shape: %s\n", first_fail ? first_fail : "?");
        chk(dup_bad == 0, "F2 cells unique and in bounds");
        chk(crossings == 0, "F2 watertight: no 8-step between open pixels crosses the curve");
        chk(chain_bad == 0, "F3 supercover inside the barrier and 4-connected");
        chk(seal_bad == 0, "F4 seal_added == 0 and flank_added == 0 on non-self-crossing shapes");
        chk(bite_bad == 0, "F5 zero near-side solid bite");
        chk(round_bad == 0, "F6 convex joints get a round join");
        std::printf("  [INFO] F7 exact AA pixels=%llu worst=%.5f, other AA pixels=%llu worst=%.5f\n",
                    static_cast<unsigned long long>(aa_checked), aa_worst,
                    static_cast<unsigned long long>(aa_loose_checked), aa_loose_worst);
        chk(aa_checked > 500 && aa_bad == 0, "F7 exact AA within 1/253 on 1-hit and adjacent 2-hit pixels");
        chk(aa_loose_bad == 0, "F7 other AA pixels within 1/32");
    }

    // ---- F4 random sane polylines ----
    {
        Rng rng(0xF4F4ULL);
        int tested = 0, bad = 0;
        for (int it = 0; it < 40000 && tested < 200; ++it) {
            Pts p;
            double x = rng.range(50.0, 110.0), y = rng.range(50.0, 110.0), a = rng.range(0.0, 2.0 * kPi);
            const int n = rng.irange(3, 24);
            p.push_back({ x, y });
            for (int i = 1; i < n; ++i) {
                a += rng.range(-1.0, 1.0);
                const double st = rng.range(3.0, 10.0);
                x += st * std::cos(a); y += st * std::sin(a);
                p.push_back({ x, y });
            }
            bool sane = true;
            for (const auto& q : p) if (q.x < 12 || q.y < 12 || q.x > 148 || q.y > 148) sane = false;
            for (size_t i = 0; i + 1 < p.size() && sane; ++i)
                for (size_t j = i + 2; j + 1 < p.size() && sane; ++j) {
                    // keep non-adjacent segments well apart (no self-crossing, no P6 interaction)
                    const double d = std::min({ sf_poly_detail::point_seg_dist(p[i].x, p[i].y, p[j].x, p[j].y, p[j + 1].x, p[j + 1].y),
                                                sf_poly_detail::point_seg_dist(p[i + 1].x, p[i + 1].y, p[j].x, p[j].y, p[j + 1].x, p[j + 1].y),
                                                sf_poly_detail::point_seg_dist(p[j].x, p[j].y, p[i].x, p[i].y, p[i + 1].x, p[i + 1].y),
                                                sf_poly_detail::point_seg_dist(p[j + 1].x, p[j + 1].y, p[i].x, p[i].y, p[i + 1].x, p[i + 1].y) });
                    if (d < 8.0) sane = false;
                }
            if (!sane) continue;
            ++tested;
            SmartFillPolyDamStats st{};
            (void)smart_fill_centerline_polyline_dam_cells(p.data(), p.size(), (it & 1) ? 1 : -1, 2.6, 1.0, BX0, BY0, BX1, BY1, &st);
            if (st.seal_added != 0u || st.flank_added != 0u) ++bad;
        }
        std::printf("  [INFO] F4 random sane polylines tested=%d with seal additions=%d\n", tested, bad);
        chk(tested >= 150 && bad == 0, "F4 seal_added == 0 on random sane polylines");
    }

    // ---- F8 joint area function ----
    {
        Rng rng(0xF8F8ULL);
        double worst = 0.0;
        auto ref_rows = [](double x, double y, double vx, double vy, double oax, double oay, double obx, double oby, bool uni) {
            const int R = 512;
            double tot = 0.0;
            for (int r = 0; r < R; ++r) {
                const double yy = y + (r + 0.5) / R;
                auto interval = [&](double ox, double oy, double& lo, double& hi) {
                    // { qx in [x, x+1] : (qx - vx) * ox + (yy - vy) * oy <= 0 }
                    lo = x; hi = x + 1.0;
                    const double c = (yy - vy) * oy;
                    if (std::fabs(ox) < 1e-15) { if (c > 0.0) { lo = 1.0; hi = 0.0; } return; }
                    const double xb = vx - c / ox;
                    if (ox > 0.0) hi = std::min(hi, xb); else lo = std::max(lo, xb);
                };
                double la, ha, lb, hb;
                interval(oax, oay, la, ha);
                interval(obx, oby, lb, hb);
                const double A = std::max(0.0, ha - la), B = std::max(0.0, hb - lb);
                const double I = std::max(0.0, std::min(ha, hb) - std::max(la, lb));
                tot += uni ? (A + B - I) : I;
            }
            return tot / R;
        };
        for (int it = 0; it < 4000; ++it) {
            const double x = 10.0, y = 20.0;
            const double vx = x + rng.range(-0.5, 1.5), vy = y + rng.range(-0.5, 1.5);
            const double a1 = rng.range(0.0, 2.0 * kPi), a2 = rng.range(0.0, 2.0 * kPi);
            const double oax = std::cos(a1), oay = std::sin(a1), obx = std::cos(a2), oby = std::sin(a2);
            const bool uni = (it & 1) != 0;
            const double got = smart_fill_pixel_joint_near_area(x, y, vx, vy, oax, oay, obx, oby, uni);
            const double ref = ref_rows(x, y, vx, vy, oax, oay, obx, oby, uni);
            worst = std::max(worst, std::fabs(got - ref));
        }
        chk(worst < 1e-3, "F8 joint area matches an exact-row reference (intersection and union)");
        double coll = 0.0;
        for (int it = 0; it < 500; ++it) {
            const double a = rng.range(0.0, 2.0 * kPi);
            const double ox = std::cos(a), oy = std::sin(a);
            const double vx = 5.0 + rng.range(-1.0, 2.0), vy = 7.0 + rng.range(-1.0, 2.0);
            const double d = (5.5 - vx) * ox + (7.5 - vy) * oy;
            for (bool uni : { false, true }) {
                coll = std::max(coll, std::fabs(smart_fill_pixel_joint_near_area(5.0, 7.0, vx, vy, ox, oy, ox, oy, uni) -
                                                smart_fill_pixel_halfplane_area(d, ox, oy)));
            }
        }
        chk(coll < 1e-9, "F8 collinear pair equals the half-plane formula");
    }

    // ---- F9 end-to-end fill through a curved opening ----
    {
        using namespace sf::fill::smart;
        const Scene sc = arc_gap_scene();
        const Pts dp = arc_dam_pts();
        SmartFillVirtualOp op{};
        op.kind = SmartFillOpKind::Dam;
        op.polyline = dp;
        op.side_sign = +1;   // far = toward the arc centre (outside the box)
        op.cells = smart_fill_centerline_polyline_dam_cells(dp.data(), dp.size(), +1, 2.6, 1.0, 0, 0, sc.W, sc.H);
        const auto leak = run_alpha_mask(sc, 120, 150, SmartFillMode::SameTransparent, {});
        chk(leak[40u * sc.W + 120u] == 255u, "F9 without the dam the paint leaks through the opening");
        for (SmartFillMode mode : { SmartFillMode::Below, SmartFillMode::SameTransparent }) {
            const auto a = run_alpha_mask(sc, 120, 150, mode, { op });
            const bool st = (mode == SmartFillMode::SameTransparent);
            chk(a[40u * sc.W + 120u] == 0u && a[10u * sc.W + 10u] == 0u, st ? "F9 ST exterior unpainted" : "F9 Below exterior unpainted");
            chk(a[150u * sc.W + 120u] == 255u && a[93u * sc.W + 120u] == 255u, st ? "F9 ST interior and near side full" : "F9 Below interior full");
            // Centreline AA cells read their encoded fraction.
            int half_checked = 0, half_bad = 0, frac_checked = 0, frac_bad = 0, joint_checked = 0, joint_bad = 0;
            for (const auto& c : op.cells) {
                if (c.mode < 3u || sc.is_ink(c.x, c.y)) continue;
                bool near_ink = false;
                for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) if (sc.is_ink(c.x + dx, c.y + dy)) near_ink = true;
                if (near_ink) continue;
                const int expect = static_cast<int>(std::lround(255.0 * (c.mode - 2.0) / 253.0));
                const int got = a[static_cast<size_t>(c.y) * sc.W + c.x];
                ++frac_checked;
                if (std::abs(got - expect) > 3) ++frac_bad;
                if (c.mode == 129u) { ++half_checked; if (got < 126 || got > 130) ++half_bad; }
                for (const auto& v : dp) {
                    if (static_cast<int32_t>(std::floor(v.x)) == c.x && static_cast<int32_t>(std::floor(v.y)) == c.y) {
                        ++joint_checked;
                        if (std::abs(got - expect) > 2) ++joint_bad;
                    }
                }
            }
            chk(frac_checked > 20 && frac_bad * 10 <= frac_checked, "F9 AA strip paints its encoded fraction");
            chk(half_bad == 0, "F9 half-coverage centreline pixel reads 126..130");
            chk(joint_checked > 0 && joint_bad == 0, "F9 concave-joint pixels read the union area +-2");
            if (st) {
                const double a60 = 60.0 * kPi / 180.0;
                const int32_t ix = static_cast<int32_t>(kArcCx + kArcR * std::cos(a60));
                const int32_t iy = static_cast<int32_t>(kArcCy + kArcR * std::sin(a60));
                chk(sc.is_ink(ix, iy) && a[static_cast<size_t>(iy) * sc.W + ix] == 0u, "F9 ST ink anchors never painted");
            }
        }
    }

    TurboConfig cfg{};
    cfg.enabled = true;
    cfg.feature_smart_fill = true;
    TurboConfigExt ext{};
    ext.exp_smart_fill_retro_unfill = 1;
    ext.smart_fill_gap_suggestions  = 0u;
    ext.tool_sounds_enabled         = 0;
    ext.smart_fill_freehand_dam     = 1;

    // ---- F10 side vote on C / U / S dams + self-check flip ----
    {
        struct VoteCase { const char* name; Pts pts; int32_t sx, sy; };
        const std::vector<VoteCase> cases = {
            { "C", shape_arc(100.0, 100.0, 40.0, 40.0, 320.0, 10.0), 100, 100 },
            { "U", shape_u(100.0, 90.0, 30.0, 40.0), 100, 80 },
            { "S", shape_s(100.0, 120.0, 10.0, 120.0, 40), 100, 30 },
        };
        for (const auto& vc : cases) {
            for (int rev = 0; rev < 2; ++rev) {
                CspSmartFillBridge br;
                br.init(nullptr);
                Pts p = vc.pts;
                if (rev) std::reverse(p.begin(), p.end());
                const bool made = make_synthetic_session(br, 200, 200, vc.sx, vc.sy, 1 << 30, ext);
                const SmartFillPolySide sd = smart_fill_polyline_side(p.data(), p.size(), vc.sx + 0.5, vc.sy + 0.5);
                const int want = -sd.sign;
                const int got = br.test_resolve_polyline_side(p);
                char msg[96];
                std::snprintf(msg, sizeof(msg), "F10 vote puts the far side away from the seed (%s, %s)", vc.name, rev ? "reversed" : "forward");
                chk(made && got == want, msg);
            }
        }
        // Self-check on the real arc-gap scene: a wrong side leaves the far probes painted; the flip fixes it.
        CspSmartFillBridge br;
        br.init(nullptr);
        const Scene sc = arc_gap_scene();
        chk(make_session(br, sc, 120, 150, ext), "F10 arc-gap session starts");
        const Pts dp = arc_dam_pts();
        chk(br.test_resolve_polyline_side(dp) == +1, "F10 vote on the arc-gap leak picks the outside as the far side");
        SmartFillVirtualOp wrong{};
        wrong.kind = SmartFillOpKind::Dam;
        wrong.polyline = dp;
        br.test_build_polyline_dam_op(wrong, -1);
        if (auto* ops = br.test_active_ops_mut()) ops->push_back(wrong);
        uint64_t px = 0ULL;
        chk(br.test_refill_active_offline(ext, px), "F10 offline refill with the wrong side");
        const auto rw = br.test_polyline_side_reach(wrong);
        chk(rw.second > rw.first, "F10 wrong side: far probes reached more than near probes");
        if (auto* ops = br.test_active_ops_mut()) {
            br.test_build_polyline_dam_op(ops->back(), +1);
            const SmartFillVirtualOp fixed = ops->back();
            chk(br.test_refill_active_offline(ext, px), "F10 offline refill after the flip");
            const auto rf = br.test_polyline_side_reach(fixed);
            chk(rf.first > rf.second && rf.second == 0u, "F10 flipped side: near probes reached, far probes not");
        }
    }

    // ---- F9b/F12/F11 bridge: accept, history, undo, re-apply, Far-Side Flip ----
    {
        CspSmartFillBridge br;
        br.init(nullptr);
        const Scene sc = arc_gap_scene();
        chk(make_session(br, sc, 120, 150, ext), "F12 session starts");
        const uint64_t prev = br.test_count_session_reached();
        const Pts dp = arc_dam_pts();
        const uint64_t refills0 = br.test_refill_calls();
        const bool acc = br.test_apply_manual_dam_polyline(dp, cfg, ext);
        const SmartFillFreehandCommit tel = br.last_freehand_commit();
        chk(acc && tel.accepted && tel.sigma == +1 && !tel.flipped, "F12 arc dam accepted with the outside as far side");
        chk(tel.seal_added == 0u && tel.cells > 0u && tel.sealed > 10000, "F12 telemetry: no seal additions, real seal");
        chk(br.test_refill_calls() == refills0 + 1u, "F12 accepted dam requests one refill");
        chk(br.freehand_commits() == 1u, "F12 freehand commit counter");
        const auto* ops = br.test_active_ops();
        chk(ops && ops->size() == 1u && ops->back().polyline.size() == dp.size() && ops->back().side_sign == +1,
            "F12 op stores the polyline and side");
        const std::vector<SmartFillPixelCoord> cells1 = ops ? ops->back().cells : std::vector<SmartFillPixelCoord>{};
        if (ops && !ops->empty()) {
            const auto& o = ops->back();
            const SmartFillPolySide ps = smart_fill_polyline_side(o.polyline.data(), o.polyline.size(), o.pin_x, o.pin_y);
            chk(ps.dist < 1e-6, "F12 the ring (pin) sits on the curve");
            chk(o.dir_y < -0.9, "F12 dir points to the far side at the pin");
        }
        uint64_t px = 0ULL;
        chk(br.test_refill_active_offline(ext, px), "F12 offline refill");
        const uint64_t after = br.test_count_session_reached();
        chk(after + 10000ULL < prev, "F12 refill pulled the leak back");

        // F11 Far-Side Flip: click outside (far side) -> side flips, pin unchanged, cells re-rasterised.
        const double pin_x = ops->back().pin_x, pin_y = ops->back().pin_y;
        br.test_try_far_side_flip(120, 60, cfg, ext);
        chk(br.test_active_hist_size() == 2u, "F11 flip pushes session history");
        const auto* hb = br.test_active_hist_back();
        chk(hb && hb->ops.size() == 1u && hb->ops[0].polyline.size() == dp.size() && hb->ops[0].side_sign == +1,
            "F12 history snapshot carries polyline and side_sign");
        ops = br.test_active_ops();
        chk(ops && ops->back().side_sign == -1 && ops->back().pin_x == pin_x && ops->back().pin_y == pin_y &&
            !cells_equal(ops->back().cells, cells1), "F11 click on the far side flips the curved dam");
        chk(br.test_refill_active_offline(ext, px), "F11 offline refill after the flip");
        {
            const auto m = run_alpha_mask(sc, 120, 60, sf::fill::smart::SmartFillMode::SameTransparent, *ops);
            chk(m[60u * sc.W + 120u] == 255u && m[150u * sc.W + 120u] == 0u, "F11 refill keeps the clicked side");
        }
        // Undo the flip, then the dam.
        chk(br.test_undo_op_offline(ext, px) && br.test_active_ops()->back().side_sign == +1, "F12 undo restores the side");
        chk(br.test_count_session_reached() == after, "F12 undo restores the filled count");
        chk(br.test_undo_op_offline(ext, px) && br.test_active_ops()->empty(), "F12 undo removes the dam");
        chk(br.test_count_session_reached() == prev, "F12 undo restores the leak");
        // Redo by re-applying: identical cells.
        chk(br.test_apply_manual_dam_polyline(dp, cfg, ext) && cells_equal(br.test_active_ops()->back().cells, cells1),
            "F12 re-applying gives identical cells");

        // U-shaped dam: the single pin normal is wrong beside an arm; the nearest-feature side is right.
        const Pts u = shape_u(100.0, 100.0, 20.0, 30.0);
        SmartFillVirtualOp uop{};
        uop.kind = SmartFillOpKind::Dam;
        uop.polyline = u;
        CspSmartFillBridge bu;
        bu.init(nullptr);
        chk(make_synthetic_session(bu, 200, 200, 100, 100, 112, ext), "F11 U session starts");
        // Far side = outside the U (the seed at the U's centre is on the near side).
        const SmartFillPolySide us = smart_fill_polyline_side(u.data(), u.size(), 100.5, 100.5);
        bu.test_build_polyline_dam_op(uop, -us.sign);
        if (auto* uo = bu.test_active_ops_mut()) uo->push_back(uop);
        const int32_t cxk = 125, cyk = 80;   // outside the right arm, above the pin, unreached
        const double dot = (cxk + 0.5 - uop.pin_x) * uop.dir_x + (cyk + 0.5 - uop.pin_y) * uop.dir_y;
        const SmartFillPolySide cs = smart_fill_polyline_side(u.data(), u.size(), cxk + 0.5, cyk + 0.5);
        chk(dot <= 0.0 && cs.sign * uop.side_sign > 0, "F11 U case: pin normal says near, nearest feature says far");
        const double upx = uop.pin_x, upy = uop.pin_y;
        bu.test_try_far_side_flip(cxk, cyk, cfg, ext);
        const auto* uo2 = bu.test_active_ops();
        chk(uo2 && uo2->back().side_sign == -uop.side_sign && uo2->back().pin_x == upx && uo2->back().pin_y == upy &&
            !cells_equal(uo2->back().cells, uop.cells), "F11 U case flips the side, keeps the pin, re-rasterises");
    }

    // ---- F13 / F14 dry-run acceptance ----
    {
        const Scene sc = wall_room_scene();
        CspSmartFillBridge br;
        br.init(nullptr);
        chk(make_session(br, sc, 150, 50, ext), "F13 wall-room session starts");
        const Pts dp = wall_room_dam_pts();
        const uint64_t r0 = br.test_refill_calls();
        const bool acc = br.test_apply_manual_dam_polyline(dp, cfg, ext);
        const SmartFillFreehandCommit t = br.last_freehand_commit();
        std::printf("  [INFO] F13 prev=%llu new=%llu lost=%llu sealed=%lld cells=%u sigma=%d flipped=%d\n",
                    static_cast<unsigned long long>(t.prev), static_cast<unsigned long long>(t.new_filled),
                    static_cast<unsigned long long>(t.lost), static_cast<long long>(t.sealed), t.cells, t.sigma, t.flipped ? 1 : 0);
        chk(acc && t.accepted && t.sigma == +1, "F13 dam lying mostly on ink is accepted");
        chk(t.sealed >= 300 && t.sealed <= 600, "F13 sealed count matches the room");
        chk(!(t.prev > t.new_filled + t.cells), "F13 the legacy straight-dam formula would have rejected it");
        chk(br.test_refill_calls() == r0 + 1u, "F13 one refill requested");

        // F14: strokes that seal nothing are rejected with nothing changed.
        CspSmartFillBridge b2;
        b2.init(nullptr);
        chk(make_session(b2, sc, 150, 50, ext), "F14 session starts");
        const size_t ops0 = b2.test_active_ops()->size(), hist0 = b2.test_active_hist_size();
        const uint64_t rr0 = b2.test_refill_calls();
        const Pts open_paint = shape_s(130.0, 50.0, 10.0, 140.0, 30);
        chk(!b2.test_apply_manual_dam_polyline(open_paint, cfg, ext) && !b2.last_freehand_commit().accepted,
            "F14 stroke through open paint is rejected");
        Pts unfilled = shape_s(130.0, 150.0, 10.0, 140.0, 30);
        chk(!b2.test_apply_manual_dam_polyline(unfilled, cfg, ext) && b2.last_freehand_commit().lost == 0u,
            "F14 stroke over unfilled area is rejected");
        chk(b2.test_active_ops()->size() == ops0 && b2.test_active_hist_size() == hist0 && b2.test_refill_calls() == rr0,
            "F14 rejected strokes change nothing and never refill");
    }

    // ---- F15 capture ----
    {
        using Src = SmartFillFreehandCapture::Src;
        SmartFillFreehandCapture c;
        // Spacing at zoom 0.25 / 1 / 8 (client px per canvas px).
        for (double z : { 0.25, 1.0, 8.0 }) {
            c.begin(true, Src::Mouse, 0.0, 0.0, 0.0, 0.0, 0ULL);
            for (int i = 1; i <= 400; ++i) c.add(Src::Mouse, i * 0.5, 0.0, i * 0.5 / z, 0.0, static_cast<uint64_t>(i));
            bool spacing_ok = true;
            for (size_t i = 1; i < c.pts.size(); ++i) {
                const double dc = c.pts[i].x - c.pts[i - 1].x;
                if (dc < SmartFillFreehandCapture::kMinStepCanvasPx - 1e-9 || dc * z < SmartFillFreehandCapture::kMinStepClientPx - 1e-9) spacing_ok = false;
            }
            chk(spacing_ok && c.pts.size() >= 2u, "F15 point spacing respects 3 client px and 0.75 canvas px");
        }
        // Cap compaction keeps first and last, never truncates.
        c.begin(true, Src::Mouse, 0.0, 0.0, 0.0, 0.0, 0ULL);
        for (int i = 1; i <= 5000; ++i) c.add(Src::Mouse, i * 4.0, 0.0, i * 4.0, std::sin(i * 0.1), static_cast<uint64_t>(i));
        chk(c.pts.size() <= SmartFillFreehandCapture::kMaxPts && c.pts.front().x == 0.0 && c.step_client_px > 3.0,
            "F15 cap compaction keeps the first point and doubles the spacing");
        c.finish(20004.0, 0.0, 20004.0, 0.0);
        chk(c.pts.back().x == 20004.0 && c.pts.size() <= SmartFillFreehandCapture::kMaxPts, "F15 finish forces the last point");
        // Source latch: a lagging lower-priority stream is dropped; failover after 60 ms of silence.
        c.begin(true, Src::Pointer, 0.0, 0.0, 0.0, 0.0, 1000ULL);
        chk(c.add(Src::Pointer, 10.0, 0.0, 10.0, 0.0, 1010ULL), "F15 owning source appends");
        chk(!c.add(Src::Mouse, 30.0, 5.0, 30.0, 5.0, 1020ULL), "F15 lower-priority duplicate stream is dropped");
        chk(!c.add(Src::Wintab, 40.0, 5.0, 40.0, 5.0, 1030ULL), "F15 Wintab duplicate stream is dropped");
        chk(c.add(Src::Mouse, 50.0, 0.0, 50.0, 0.0, 1100ULL) && c.src == Src::Mouse, "F15 failover after 60 ms of silence");
        chk(c.add(Src::Pointer, 60.0, 0.0, 60.0, 0.0, 1101ULL) && c.src == Src::Pointer, "F15 higher priority source takes over");
        // reset() clears everything.
        c.reset();
        chk(!c.enabled && c.pts.empty() && c.src == Src::None && c.max_excursion_px == 0.0 && c.step_client_px == 3.0,
            "F15 reset clears everything");
        // Disabled capture stores nothing but still tracks excursion.
        c.begin(false, Src::Mouse, 0.0, 0.0, 0.0, 0.0, 0ULL);
        chk(!c.add(Src::Mouse, 20.0, 0.0, 20.0, 0.0, 5ULL) && c.pts.empty() && c.max_excursion_px == 20.0, "F15 disabled capture stores nothing");
        // A loop returning to its start is not a click.
        c.begin(true, Src::Mouse, 0.0, 0.0, 0.0, 0.0, 0ULL);
        for (int i = 1; i <= 40; ++i) {
            const double a = 2.0 * kPi * i / 40.0;
            c.add(Src::Mouse, 30.0 * std::sin(a), 30.0 - 30.0 * std::cos(a), 30.0 * std::sin(a), 30.0 - 30.0 * std::cos(a), static_cast<uint64_t>(i));
        }
        chk(c.max_excursion_px > 50.0, "F15 max excursion separates a returning loop from a click");
    }

    // ---- F16 finalize ----
    {
        Rng rng(0xF16ULL);
        Pts straight;
        for (int i = 0; i <= 60; ++i) straight.push_back({ 10.0 + i * 2.0, 50.0 + ((i == 0 || i == 60) ? 0.0 : rng.range(-1.2, 1.2)) });
        Pts s1 = straight;
        chk(!smart_fill_finalize_dam_polyline(s1, 1.0), "F16 straight stroke with small wobble falls back to the straight dam");
        Pts oab;
        for (int i = 0; i <= 30; ++i) oab.push_back({ 10.0 + i * 2.0, 50.0 });
        for (int i = 0; i <= 25; ++i) oab.push_back({ 70.0 - i * 2.0, 53.0 });
        Pts s2 = oab;
        chk(smart_fill_finalize_dam_polyline(s2, 1.0), "F16 out-and-back stroke is not straight");
        Pts curve;
        for (int i = 0; i <= 200; ++i) curve.push_back({ 20.0 + i * 0.8, 60.0 + 25.0 * std::sin(i * 0.05) + rng.range(-0.2, 0.2) });
        Pts s3 = curve;
        chk(smart_fill_finalize_dam_polyline(s3, 1.0) && s3.size() >= 3u && s3.size() < curve.size(), "F16 curve simplified");
        double dev = 0.0;
        for (const auto& q : curve) {
            double best = 1e30;
            for (size_t j = 0; j + 1 < s3.size(); ++j)
                best = std::min(best, sf_poly_detail::point_seg_dist(q.x, q.y, s3[j].x, s3[j].y, s3[j + 1].x, s3[j + 1].y));
            dev = std::max(dev, best);
        }
        chk(dev <= 0.75 + 1e-9, "F16 RDP deviation <= epsilon");
        chk(s3.front().x == curve.front().x && s3.back().x == curve.back().x, "F16 endpoints kept exactly");
        Pts spur = { { 10, 10 }, { 50, 10 }, { 52.5, 12.5 }, { 50.5, 10.8 }, { 100, 10 } };
        Pts s4 = spur;
        chk(smart_fill_finalize_dam_polyline(s4, 1.0), "F16 spur stroke finalizes");
        bool spur_left = false;
        for (const auto& q : s4) if (q.x == 52.5 && q.y == 12.5) spur_left = true;
        chk(!spur_left, "F16 jitter spur removed");
        Pts big;
        for (int i = 0; i < 4000; ++i) big.push_back({ 100.0 + 80.0 * std::cos(i * 0.37), 100.0 + 80.0 * std::sin(i * 0.53) + i * 0.01 });
        Pts s5 = big;
        chk(smart_fill_finalize_dam_polyline(s5, 1.0) && s5.size() <= 512u, "F16 output capped at 512 points");
        Pts lasso = shape_arc(100.0, 100.0, 40.0, 0.0, 357.0, 6.0);
        Pts s6 = lasso;
        chk(smart_fill_finalize_dam_polyline(s6, 1.0) && s6.back().x == s6.front().x && s6.back().y == s6.front().y,
            "F16 auto-close appends the first point");
        Pts tiny = { { 1, 1 }, { 1.0005, 1 } };
        chk(!smart_fill_finalize_dam_polyline(tiny, 1.0), "F16 fewer than 3 points -> straight");
    }

    // ---- F17 / F18 message-driven: setting off, mid-drag toggle, feature off, cancel paths ----
    {
        WNDCLASSW wc{};
        wchar_t cls[64]{};
        std::swprintf(cls, 64, L"CspTurboSfFreehandTest_%p", static_cast<const void*>(&fails));
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = cls;
        RegisterClassW(&wc);
        HWND hw = CreateWindowExW(0, cls, L"", WS_POPUP, 0, 0, 400, 400, nullptr, nullptr, wc.hInstance, nullptr);
        chk(hw != nullptr, "F17 test window created");
        if (hw) {
            const Scene sc = arc_gap_scene();
            CanvasViewportTransform xf{};
            xf.valid = true; xf.clip_x0 = 0; xf.clip_y0 = 0; xf.clip_x1 = 400; xf.clip_y1 = 400;
            const Pts dp = arc_dam_pts();
            auto mk = [&](UINT m, double cx, double cy, WPARAM wp = 0) {
                MSG msg{};
                msg.hwnd = hw;
                msg.message = m;
                msg.wParam = wp;
                POINT p{ static_cast<LONG>(std::lround(cx - 0.5)), static_cast<LONG>(std::lround(cy - 0.5)) };
                ClientToScreen(hw, &p);
                msg.pt = p;
                return msg;
            };
            auto start = [&](CspSmartFillBridge& br) {
                br.init(nullptr);
                const bool ok = make_session(br, sc, 120, 150, ext);
                br.test_set_viewport(xf);
                br.set_test_quick_unfill_bindings(nullptr, true, false, true, false, false);   // mock: Shift held
                return ok;
            };
            // Drives press, a curved drag along the arc, release. The ext copies decide the setting at each phase.
            auto drive = [&](CspSmartFillBridge& br, const TurboConfigExt& e_press, const TurboConfigExt& e_move,
                             const TurboConfigExt& e_up) {
                MSG d = mk(WM_LBUTTONDOWN, dp.front().x, dp.front().y, MK_LBUTTON | MK_SHIFT);
                const bool c0 = br.handle_pretranslate_msg(&d, hw, cfg, e_press);
                for (int i = 1; i <= 60; ++i) {
                    const double a = (60.0 + i) * kPi / 180.0;
                    MSG mv = mk(WM_MOUSEMOVE, kArcCx + kArcR * std::cos(a), kArcCy + kArcR * std::sin(a), MK_LBUTTON | MK_SHIFT);
                    br.handle_pretranslate_msg(&mv, hw, cfg, e_move);
                }
                MSG u = mk(WM_LBUTTONUP, dp.back().x, dp.back().y, MK_SHIFT);
                const bool c1 = br.handle_pretranslate_msg(&u, hw, cfg, e_up);
                return c0 && c1;
            };
            TurboConfigExt on = ext, off = ext;
            on.smart_fill_freehand_dam = 1;
            off.smart_fill_freehand_dam = 0;
            {
                CspSmartFillBridge br;
                chk(start(br), "F17 session (setting on)");
                chk(drive(br, on, on, on), "F17 Shift+drag consumed");
                const auto* ops = br.test_active_ops();
                chk(ops && ops->size() == 1u && ops->back().polyline.size() >= 3u, "F17 setting on: curved drag gives a free-draw dam");
            }
            {
                CspSmartFillBridge br;
                chk(start(br), "F17 session (setting off)");
                MSG d = mk(WM_LBUTTONDOWN, dp.front().x, dp.front().y, MK_LBUTTON | MK_SHIFT);
                br.handle_pretranslate_msg(&d, hw, cfg, off);
                chk(br.test_drag_active() && !br.test_drag_capture_enabled() && br.test_drag_capture_points() == 0u,
                    "F17 setting off: no capture at press");
                br.test_clear_active_session_only();
                chk(start(br), "F17 session restart");
                chk(drive(br, off, off, off), "F17 setting off: drag consumed");
                const auto* ops = br.test_active_ops();
                bool straight_ok = ops && ops->size() == 1u && ops->back().polyline.empty();
                if (straight_ok) {
                    const auto& o = ops->back();
                    const auto ref = smart_fill_centerline_dam_cells(o.ax, o.ay, o.bx, o.by, o.dir_x, o.dir_y, 2.6, 0.5, 0, 0, sc.W, sc.H);
                    straight_ok = (ref.size() == o.cells.size());
                    for (size_t i = 0; straight_ok && i < ref.size(); ++i)
                        straight_ok = ref[i].x == o.cells[i].x && ref[i].y == o.cells[i].y && ref[i].mode == o.cells[i].mode;
                }
                chk(straight_ok, "F17 setting off: straight dam, cells equal the straight function");
            }
            {
                CspSmartFillBridge br;
                chk(start(br), "F17 session (mid-drag toggle)");
                chk(drive(br, on, on, off), "F17 mid-drag toggle consumed");
                const auto* ops = br.test_active_ops();
                chk(ops && ops->size() == 1u && ops->back().polyline.empty(), "F17 toggled off mid-drag: straight dam");
            }
            {
                CspSmartFillBridge br;
                chk(start(br), "F17 session (feature off)");
                TurboConfig c2 = cfg;
                c2.enabled = false;   // Stock Mode / master off
                MSG d = mk(WM_LBUTTONDOWN, dp.front().x, dp.front().y, MK_LBUTTON | MK_SHIFT);
                const bool consumed = br.handle_pretranslate_msg(&d, hw, c2, on);
                chk(!consumed && !br.has_active_session() && !br.test_drag_active() && br.test_drag_capture_points() == 0u,
                    "F17 Stock Mode: session cleared, Shift+drag passes to CSP");
            }
            // F18 cancel paths.
            auto begin_drag = [&](CspSmartFillBridge& br) {
                MSG d = mk(WM_LBUTTONDOWN, dp.front().x, dp.front().y, MK_LBUTTON | MK_SHIFT);
                br.handle_pretranslate_msg(&d, hw, cfg, on);
                for (int i = 1; i <= 20; ++i) {
                    const double a = (60.0 + i) * kPi / 180.0;
                    MSG mv = mk(WM_MOUSEMOVE, kArcCx + kArcR * std::cos(a), kArcCy + kArcR * std::sin(a), MK_LBUTTON | MK_SHIFT);
                    br.handle_pretranslate_msg(&mv, hw, cfg, on);
                }
                return br.test_drag_active() && br.test_drag_capture_points() >= 3u;
            };
            const UINT cancel_msgs[3] = { WM_KEYDOWN, WM_RBUTTONDOWN, WM_CAPTURECHANGED };
            const char* names[3] = { "F18 Esc clears the capture", "F18 right button clears the capture",
                                     "F18 capture change clears the capture" };
            for (int k = 0; k < 3; ++k) {
                CspSmartFillBridge br;
                start(br);
                const bool began = begin_drag(br);
                MSG cm = mk(cancel_msgs[k], dp.front().x, dp.front().y);
                if (cancel_msgs[k] == WM_KEYDOWN) cm.wParam = VK_ESCAPE;
                br.handle_pretranslate_msg(&cm, hw, cfg, on);
                chk(began && !br.test_drag_active() && br.test_drag_capture_points() == 0u && br.test_active_ops()->empty(), names[k]);
            }
            {
                CspSmartFillBridge br;
                start(br);
                const bool began = begin_drag(br);
                br.commit_and_clear_session(false);
                chk(began && !br.test_drag_active() && br.test_drag_capture_points() == 0u, "F18 commit_and_clear_session clears the capture");
            }
            {
                CspSmartFillBridge br;
                start(br);
                const bool began = begin_drag(br);
                br.test_clear_active_session_only();
                chk(began && !br.test_drag_active() && br.test_drag_capture_points() == 0u, "F18 clear_active_session_only clears the capture");
            }
            DestroyWindow(hw);
        }
        UnregisterClassW(cls, GetModuleHandleW(nullptr));
    }

    // ---- F19 overlay ----
    {
        const int W = 260, H = 200;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        chk(dc && bmp && bits, "F19 memory DC");
        if (dc && bmp && bits) {
            HGDIOBJ old = SelectObject(dc, bmp);
            CanvasViewportTransform xf{};
            xf.valid = true; xf.clip_x0 = 0; xf.clip_y0 = 0; xf.clip_x1 = W; xf.clip_y1 = H;
            auto px = [&](int x, int y) { return static_cast<const uint32_t*>(bits)[static_cast<size_t>(y) * W + x] & 0x00FFFFFFu; };
            auto clear = [&]() { std::memset(bits, 0, static_cast<size_t>(W) * H * 4u); };
            auto near_painted = [&](double cx, double cy) {
                double wx = 0.0, wy = 0.0;
                xf.canvas_to_client(cx, cy, wx, wy);
                const int ix = static_cast<int>(std::lround(wx)), iy = static_cast<int>(std::lround(wy));
                for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                    const int x = ix + dx, y = iy + dy;
                    if (x >= 0 && y >= 0 && x < W && y < H && px(x, y) != 0u) return true;
                }
                return false;
            };
            const Pts curve = shape_s(130.0, 100.0, 30.0, 180.0, 40);
            SmartFillVirtualOp op{};
            op.kind = SmartFillOpKind::Dam;
            op.polyline = curve;
            op.side_sign = 1;
            op.ax = curve.front().x; op.ay = curve.front().y; op.bx = curve.back().x; op.by = curve.back().y;
            op.pin_x = curve[20].x; op.pin_y = curve[20].y;
            const std::vector<SmartFillLeakPin> no_leaks;
            const std::vector<SmartFillPinchPin> no_pinch;
            clear();
            draw_smart_fill_overlay_gdi(dc, xf, no_leaks, no_pinch, { op }, SmartFillPinHit{}, false, SmartFillOpKind::Dam,
                                        0, 0, 0, 0, 0ULL, 0ULL);
            GdiFlush();
            const double S = smart_fill_polyline_length(curve.data(), curve.size());
            int hit_placed = 0;
            for (int k = 1; k <= 5; ++k) {
                double x = 0, y = 0, ux = 0, uy = 0;
                smart_fill_polyline_at(curve.data(), curve.size(), S * k / 6.0, x, y, ux, uy);
                if (near_painted(x, y)) ++hit_placed;
            }
            chk(hit_placed == 5, "F19 placed free-draw dam draws along the curve");
            // Live drag preview with the captured points and the cursor tail.
            clear();
            const Pts live(curve.begin(), curve.begin() + 30);
            draw_smart_fill_overlay_gdi(dc, xf, no_leaks, no_pinch, {}, SmartFillPinHit{}, true, SmartFillOpKind::Dam,
                                        curve.front().x, curve.front().y, curve.back().x, curve.back().y, 0ULL, 0ULL,
                                        false, nullptr, nullptr, &live);
            GdiFlush();
            const double S2 = smart_fill_polyline_length(live.data(), live.size());
            int hit_live = 0;
            for (int k = 1; k <= 5; ++k) {
                double x = 0, y = 0, ux = 0, uy = 0;
                smart_fill_polyline_at(live.data(), live.size(), S2 * k / 6.0, x, y, ux, uy);
                if (near_painted(x, y)) ++hit_live;
            }
            chk(hit_live == 5, "F19 live drag preview follows the stroke");
            // Legacy call (straight op scene) renders exactly as before with and without the new argument.
            SmartFillVirtualOp sop{};
            sop.kind = SmartFillOpKind::Dam;
            sop.ax = 30; sop.ay = 40; sop.bx = 200; sop.by = 150; sop.pin_x = 115; sop.pin_y = 95;
            clear();
            draw_smart_fill_overlay_gdi(dc, xf, no_leaks, no_pinch, { sop }, SmartFillPinHit{}, true, SmartFillOpKind::Dam,
                                        20, 180, 240, 20, 0ULL, 0ULL, false, nullptr, nullptr);
            GdiFlush();
            const std::vector<uint32_t> legacy(static_cast<const uint32_t*>(bits), static_cast<const uint32_t*>(bits) + W * H);
            clear();
            draw_smart_fill_overlay_gdi(dc, xf, no_leaks, no_pinch, { sop }, SmartFillPinHit{}, true, SmartFillOpKind::Dam,
                                        20, 180, 240, 20, 0ULL, 0ULL, false, nullptr, nullptr, nullptr);
            GdiFlush();
            const std::vector<uint32_t> now(static_cast<const uint32_t*>(bits), static_cast<const uint32_t*>(bits) + W * H);
            bool any = false;
            for (uint32_t v : legacy) if (v & 0x00FFFFFFu) { any = true; break; }
            chk(any && legacy == now, "F19 legacy straight-op scene renders identically");
            SelectObject(dc, old);
        }
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
    }

    // ---- F20 INI round-trip, ABI, panel ----
    {
        static_assert(offsetof(TurboConfigExt, exp_disable_alt_menu) == 888u, "exp_disable_alt_menu offset unchanged");
        static_assert(offsetof(TurboConfigExt, smart_fill_freehand_dam) == 892u, "smart_fill_freehand_dam appended at the tail");
        static_assert(sizeof(TurboConfigExt) == 920u, "TurboConfigExt size");
        static_assert(sizeof(TurboStats) == 3584u, "TurboStats size must not change");
        static_assert(kTurboConfigExtOffset + sizeof(TurboConfigExt) <= sizeof(TurboConfig) + 1024u, "inside PaddedTurboConfig headroom");
        TurboConfig    def_cfg{};
        TurboConfigExt def_ext{};
        chk(def_ext.smart_fill_freehand_dam == 1, "F20 experimental setting defaults ON");
        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring tmp_ini = std::wstring(tmp_dir) + L"csp_turbo_sf_freehand_test.ini";
        def_ext.smart_fill_freehand_dam = 0;
        save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
        const int32_t off_loaded = load_config_ext(tmp_ini.c_str()).smart_fill_freehand_dam;
        def_ext.smart_fill_freehand_dam = 1;
        save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
        const int32_t on_loaded = load_config_ext(tmp_ini.c_str()).smart_fill_freehand_dam;
        DeleteFileW(tmp_ini.c_str());
        chk(off_loaded == 0 && on_loaded == 1, "F20 INI round-trip smart_fill_freehand_dam 0/1");
        const std::wstring missing = std::wstring(tmp_dir) + L"csp_turbo_sf_freehand_missing.ini";
        DeleteFileW(missing.c_str());
        chk(load_config_ext(missing.c_str()).smart_fill_freehand_dam == 1, "F20 missing key loads ON");
        std::vector<ConfigKv> kvs;
        serialize_config_kv(def_cfg, &def_ext, kvs);
        bool found = false;
        for (const auto& kv : kvs) if (kv.key == "smart_fill_freehand_dam") found = (kv.val == "1");
        chk(found, "F20 serialize_config_kv writes smart_fill_freehand_dam=1");
        std::string src(__FILE__);
        for (int up = 0; up < 4 && !src.empty(); ++up) src = src.substr(0, src.find_last_of("\\/"));
        const std::wstring repo_ini = std::wstring(src.begin(), src.end()) + L"\\csp_turbo.ini";
        if (GetFileAttributesW(repo_ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
            wchar_t buf[16]{};
            const DWORD got = GetPrivateProfileStringW(L"csp_turbo", L"smart_fill_freehand_dam", L"", buf, 16, repo_ini.c_str());
            chk(got > 0 && std::wcscmp(buf, L"1") == 0, "F20 repo csp_turbo.ini ships smart_fill_freehand_dam=1");
        } else {
            std::printf("  [INFO] SmartFillFreehand: repo csp_turbo.ini not found beside sources; INI default check skipped\n");
        }
        // Panel: Tools -> Smart Fill, indented under "Mark leaks to fix after a fill", experimental tag, live toggle.
        static_assert(TurboFeaturesPanel::test_widget_id_smart_fill_freehand_dam() ==
                      TurboFeaturesPanel::test_widget_id_disable_alt_menu() + 1,
                      "kWChkSmartFillFreehandDam must be appended strictly at the end of WidgetId");
        struct PaddedSf { TurboConfig val{}; uint8_t pad[1024]{}; } pc;
        TurboConfigExt* pe = turbo_config_ext_ptr(&pc.val);
        *pe = TurboConfigExt{};
        pe->exp_smart_fill_retro_unfill = 1;
        pe->panel_open_sections_mask |= 1u;   // Smart Fill section open (bit 0 = kWSecSmartFill)
        pc.val.enabled = true;
        pc.val.feature_smart_fill = true;
        auto panel = std::make_unique<TurboFeaturesPanel>();
        const int id = TurboFeaturesPanel::test_widget_id_smart_fill_freehand_dam();
        for (int pw : { 320, 260, 220 }) {
            const auto info = panel->test_checkbox_info(pw, &pc.val, 0, id);
            chk(info.present, "F20 checkbox present on the Tools tab");
            chk(info.experimental_tag, "F20 orange experimental tag");
            chk(info.section_id == TurboFeaturesPanel::test_section_id_smart_fill(), "F20 lives in the Smart Fill section");
            chk(info.checked, "F20 checked by default");
        }
        panel->test_toggle_checkbox(id);
        chk(pe->smart_fill_freehand_dam == 0, "F20 toggle turns the setting off");
        panel->test_toggle_checkbox(id);
        chk(pe->smart_fill_freehand_dam == 1, "F20 toggle turns the setting back on");
        pe->exp_smart_fill_retro_unfill = 0;
        chk(!panel->test_checkbox_info(320, &pc.val, 0, id).present, "F20 row hidden when leak marking is off");
    }

    // ---- F21 timing ----
    {
        auto time_stroke = [&](double len, int segs, double* med_us) {
            Pts p;
            for (int i = 0; i <= segs; ++i) {
                const double x = 50.0 + len * i / segs * 0.7;
                p.push_back({ x, 600.0 + 60.0 * std::sin(i * 0.25) });
            }
            std::vector<double> us;
            LARGE_INTEGER f{}, a{}, b{};
            QueryPerformanceFrequency(&f);
            size_t cells = 0;
            for (int r = 0; r < 31; ++r) {
                QueryPerformanceCounter(&a);
                const auto c = smart_fill_centerline_polyline_dam_cells(p.data(), p.size(), 1, 2.6, 1.0, 0, 0, 4000, 1200);
                QueryPerformanceCounter(&b);
                cells = c.size();
                us.push_back(static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(f.QuadPart));
            }
            std::sort(us.begin(), us.end());
            *med_us = us[us.size() / 2];
            return std::make_pair(smart_fill_polyline_length(p.data(), p.size()), cells);
        };
        double m600 = 0.0, m4000 = 0.0;
        const auto r600 = time_stroke(600.0 / 0.95, 60, &m600);
        const auto r4000 = time_stroke(4000.0 / 0.95, 400, &m4000);
        std::printf("  [INFO] F21 raster median: %.0f px stroke (60 seg) %.1f us, %zu cells; %.0f px stroke (400 seg) %.1f us, %zu cells\n",
                    r600.first, m600, r600.second, r4000.first, m4000, r4000.second);
        if (bench) chk(m600 < 1000.0, "F21 600 px stroke rasterizes in under 1 ms (median)");
    }

    // ---- F22 fuzz ----
    {
        Rng rng(0xF22F22ULL);
        int bad_chain = 0, bad_cross = 0, bad_dup = 0, bad_oob = 0;
        const int32_t FX1 = 220, FY1 = 220;
        for (int it = 0; it < 2000; ++it) {
            Pts p;
            const int n = rng.irange(3, 200);
            const int kind = it % 3;
            double x = rng.range(40.0, 180.0), y = rng.range(40.0, 180.0), a = rng.range(0.0, 2.0 * kPi);
            for (int i = 0; i < n; ++i) {
                if (kind == 0) {          // uniform scatter (self-crossing)
                    x = rng.range(12.0, 208.0); y = rng.range(12.0, 208.0);
                } else if (kind == 1) {   // random walk with sub-pixel steps and lattice snaps
                    a += rng.range(-2.5, 2.5);
                    const double st = rng.range(0.2, 6.0);
                    x = std::clamp(x + st * std::cos(a), 12.0, 208.0); y = std::clamp(y + st * std::sin(a), 12.0, 208.0);
                    if (rng.uni() < 0.3) { x = std::round(x); y = std::round(y); }
                } else {                  // smooth wandering
                    a += rng.range(-0.6, 0.6);
                    x = std::clamp(x + 4.0 * std::cos(a), 12.0, 208.0); y = std::clamp(y + 4.0 * std::sin(a), 12.0, 208.0);
                }
                p.push_back({ x, y });
            }
            const int sg = (rng.u64() & 1u) ? 1 : -1;
            const auto cells = smart_fill_centerline_polyline_dam_cells(p.data(), p.size(), sg, (it & 4) ? 4.5 : 2.6, (it & 4) ? 3.5 : 1.0,
                                                                        0, 0, FX1, FY1);
            DamMap m;
            m.build(cells, 0, 0, FX1, FY1);
            if (m.dup) ++bad_dup;
            if (m.oob) ++bad_oob;
            // Remove consecutive duplicates exactly as the rasterizer does before checking.
            Pts q;
            for (const auto& v : p) if (q.empty() || std::hypot(v.x - q.back().x, v.y - q.back().y) >= 1e-6) q.push_back(v);
            if (!supercover_chain_ok(m, q)) ++bad_chain;
            if (it % 4 == 0 && (kind != 0 || q.size() <= 24) && count_crossing_steps(m, q) != 0u) ++bad_cross;
        }
        std::printf("  [INFO] F22 fuzz: chain=%d crossing=%d dup=%d oob=%d (of 2000)\n", bad_chain, bad_cross, bad_dup, bad_oob);
        chk(bad_chain == 0, "F22 fuzz: supercover inside the barrier and 4-connected");
        chk(bad_cross == 0, "F22 fuzz: watertight against 8-steps");
        chk(bad_dup == 0 && bad_oob == 0, "F22 fuzz: unique, in-bounds cells");
    }

    std::printf(fails == 0 ? "  [PASS] Smart Fill free-draw gap dam: all checks passed\n"
                           : "  Smart Fill free-draw gap dam: %d failure(s)\n", fails);
    return fails;
}

} // namespace smart_fill_freehand_tests
