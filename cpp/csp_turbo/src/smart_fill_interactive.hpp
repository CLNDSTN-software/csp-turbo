#pragma once

#include "smart_fill.hpp"
#include "turbo_sounds.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Smart Fill v6 Interactive Retro-Active Unfill Engine (v3.8.0)
//
// Interactive leak detection, Close Off (virtual dam / retro-active unfill),
// Let Through (virtual opening), Far-Side Flip, step-back Ctrl+Z, and Alt-hold
// X-Ray preview.
// ============================================================================

struct CanvasViewportTransform {
    bool    valid          = false;
    int32_t origin_x       = 0;
    int32_t origin_y       = 0;
    int32_t clip_x0        = 0;
    int32_t clip_y0        = 0;
    int32_t clip_x1        = 0;
    int32_t clip_y1        = 0;
    double  matrix6[6]     = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 }; // view -> mip_lvl
    double  mip_scale      = 1.0;                              // double(1 << mip_lvl)
    double  zoom_scale     = 1.0;
    uint64_t stamp_ms      = 0ULL;
    double  dpi_scale      = 1.0;                              // dst_dc GetDpiScale() (1.0 at 100%)
    double  view_bias_x    = 0.0;                              // extra view-space bias when dpi_scale != 1.0
    double  view_bias_y    = 0.0;
    int32_t half_px_center = 1;                                // [CanvasViewRenderer + 0x1374]

    bool client_to_canvas(double wx, double wy, double& out_cx, double& out_cy) const noexcept {
        if (!valid || mip_scale <= 0.0 || dpi_scale <= 0.0) return false;
        const double hc   = (half_px_center != 0) ? 0.5 : 0.0;
        const double post = (half_px_center != 0) ? 0.0 : 0.5;
        const double vx   = (wx - static_cast<double>(origin_x)) * dpi_scale + view_bias_x + hc;
        const double vy   = (wy - static_cast<double>(origin_y)) * dpi_scale + view_bias_y + hc;
        out_cx = (matrix6[0] * vx + matrix6[1] * vy + matrix6[2] + post) * mip_scale;
        out_cy = (matrix6[3] * vx + matrix6[4] * vy + matrix6[5] + post) * mip_scale;
        return std::isfinite(out_cx) && std::isfinite(out_cy);
    }

    bool canvas_to_client(double cx, double cy, double& out_wx, double& out_wy) const noexcept {
        if (!valid || mip_scale <= 0.0 || dpi_scale <= 0.0) return false;
        const double hc     = (half_px_center != 0) ? 0.5 : 0.0;
        const double post   = (half_px_center != 0) ? 0.0 : 0.5;
        const double inv_ms = 1.0 / mip_scale;
        const double ux     = cx * inv_ms - post - matrix6[2];
        const double uy     = cy * inv_ms - post - matrix6[5];
        const double det    = matrix6[0] * matrix6[4] - matrix6[1] * matrix6[3];
        if (std::fabs(det) < 1e-12) return false;
        const double vx = ( matrix6[4] * ux - matrix6[1] * uy) / det;
        const double vy = (-matrix6[3] * ux + matrix6[0] * uy) / det;
        out_wx = (vx - hc - view_bias_x) / dpi_scale + static_cast<double>(origin_x);
        out_wy = (vy - hc - view_bias_y) / dpi_scale + static_cast<double>(origin_y);
        return std::isfinite(out_wx) && std::isfinite(out_wy);
    }

    bool point_in_canvas_clip(int32_t wx, int32_t wy) const noexcept {
        return valid && wx >= clip_x0 && wx < clip_x1 && wy >= clip_y0 && wy < clip_y1;
    }
};

struct SmartFillPixelCoord {
    int32_t x    = 0;
    int32_t y    = 0;
    uint8_t mode = 0u; // 0 = op default (1=Dam, 2=Open), 1 = solid dam, 3..254 = subpixel centerline dam edge
};

struct SmartFillLeakPin {
    int32_t x = 0;          // Canvas integer pixel coordinates (centered in gap)
    int32_t y = 0;
    int32_t width_px = 1;   // Shortest cut width across the escaping gap
    uint32_t bfs_dist = 0;  // Arrival BFS step
    double dir_x = 1.0;     // Direction of flow through gap
    double dir_y = 0.0;
    double ax = 0.0, ay = 0.0; // Dam endpoints across the gap (canvas coords)
    double bx = 0.0, by = 0.0;
    double cx = 0.0, cy = 0.0; // Exact fractional gap center (canvas coords)
    bool   has_center = false;
    int32_t room_seed_x = 0;   // Deep interior pixel of the detached clicked chamber (canvas coords)
    int32_t room_seed_y = 0;
    bool    has_room_seed = false;
    uint32_t pocket_idx = 0u;  // Owning pocket index in multi-pocket drag-to-fill sessions
    std::vector<SmartFillPixelCoord> dam_cells;
    std::vector<SmartFillPixelCoord> disc_cells;

    double center_x() const noexcept {
        return has_center ? cx : (static_cast<double>(x) + 0.5);
    }
    double center_y() const noexcept {
        return has_center ? cy : (static_cast<double>(y) + 0.5);
    }
};

struct SmartFillPinchPin {
    double x = 0.0;         // Midpoint of blocked pinch (canvas coords)
    double y = 0.0;
    int32_t ax = 0, ay = 0; // Filled side endpoint
    int32_t bx = 0, by = 0; // Empty pocket endpoint
    double dir_x = 1.0;
    double dir_y = 0.0;
};

enum class SmartFillOpKind : uint8_t {
    Dam  = 1, // Virtual barrier (Close Off / Retro-active Unfill)
    Open = 2, // Virtual opening (Let Through)
};

// Canvas-space point of a free-draw (Shift+drag) gap dam stroke.
struct SmartFillDamPt {
    double x = 0.0;
    double y = 0.0;
};

struct SmartFillVirtualOp {
    SmartFillOpKind kind = SmartFillOpKind::Dam;
    double ax = 0.0, ay = 0.0;          // polyline: first point
    double bx = 0.0, by = 0.0;          // polyline: last point
    double pin_x = 0.0, pin_y = 0.0;    // polyline: point at half arc length (the ring sits on the curve)
    double dir_x = 1.0, dir_y = 0.0;    // polyline: outward (far) unit normal at the pin = side_sign * m_mid
    bool   upgraded_seal = false;
    std::vector<SmartFillPixelCoord> cells;
    // v1.0.4 free-draw dam (appended). Empty polyline = straight segment, exactly as before.
    std::vector<SmartFillDamPt> polyline;   // >= 3 points when used
    int8_t side_sign = 0;                   // +1 far = left normal of travel, -1 far = right, 0 = straight op
};

struct SmartFillHistSnap {
    std::vector<SmartFillVirtualOp>  ops;
    int32_t                          seed_x = 0;
    int32_t                          seed_y = 0;
    std::vector<SmartFillPixelCoord> pocket_seeds;
};

// Rasterize all pixels within Euclidean distance <= r of segment (x0,y0)-(x1,y1)
// clipped to [0, w) x [0, h) in canvas-local coords (exact parity with bottleneck-demo.html lineCells).
inline std::vector<SmartFillPixelCoord> smart_fill_line_cells(
    double x0, double y0, double x1, double y1, double r,
    int32_t min_x, int32_t min_y, int32_t max_x, int32_t max_y
) {
    std::vector<SmartFillPixelCoord> out;
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    const double l2 = (dx * dx + dy * dy > 1e-9) ? (dx * dx + dy * dy) : 1e-9;
    const int32_t ax = std::max(min_x, static_cast<int32_t>(std::floor(std::min(x0, x1) - r - 1.0)));
    const int32_t bx = std::min(max_x - 1, static_cast<int32_t>(std::ceil(std::max(x0, x1) + r + 1.0)));
    const int32_t ay = std::max(min_y, static_cast<int32_t>(std::floor(std::min(y0, y1) - r - 1.0)));
    const int32_t by = std::min(max_y - 1, static_cast<int32_t>(std::ceil(std::max(y0, y1) + r + 1.0)));
    if (ax > bx || ay > by) return out;
    const double r2 = r * r;
    for (int32_t y = ay; y <= by; ++y) {
        for (int32_t x = ax; x <= bx; ++x) {
            const double qx = static_cast<double>(x) + 0.5 - x0;
            const double qy = static_cast<double>(y) + 0.5 - y0;
            const double t  = std::clamp((qx * dx + qy * dy) / l2, 0.0, 1.0);
            const double ex = qx - dx * t;
            const double ey = qy - dy * t;
            if (ex * ex + ey * ey <= r2) {
                out.push_back(SmartFillPixelCoord{ x, y });
            }
        }
    }
    return out;
}

// Exact analytical area fraction of unit pixel [x, x+1) x [y, y+1) lying on the
// near side (signed_dist <= 0) of a line with outward unit normal (nx, ny), where `d`
// is the signed distance from the line to the pixel center (x + 0.5, y + 0.5) along (nx, ny).
inline double smart_fill_pixel_halfplane_area(double d, double nx, double ny) noexcept {
    double a = std::fabs(nx);
    double b = std::fabs(ny);
    if (b > a) std::swap(a, b);
    const double half_ext = 0.5 * (a + b);
    if (d <= -half_ext) return 1.0;
    if (d >=  half_ext) return 0.0;
    if (b < 1e-6) {
        return std::clamp(0.5 - d, 0.0, 1.0);
    }
    const double s = half_ext - d;
    if (s <= b) {
        return std::clamp((s * s) / (2.0 * a * b), 0.0, 1.0);
    }
    if (s <= a) {
        return std::clamp((s - 0.5 * b) / a, 0.0, 1.0);
    }
    const double r = (a + b) - s;
    return std::clamp(1.0 - (r * r) / (2.0 * a * b), 0.0, 1.0);
}

// Rasterize a watertight one-sided virtual dam along segment (x0, y0)-(x1, y1) whose filled
// boundary stops along the EXACT center of the line (d = 0):
//   - Near side (d <= -half_ext): untouched (ov = 0) -> 100% filled.
//   - Centerline straddling strip (-half_ext < d < +half_ext): mode = 3..254 encoding exact
//     near-side pixel area fraction (solid h8=255 barrier in Stage 2; exact AA coverage in Stage 3).
//   - Far side (+half_ext <= d <= eff_depth): mode = 1 solid watertight barrier strictly behind
//     the centerline (outward unit normal (nx, ny) points from near/filled side into far/blocked side).
inline std::vector<SmartFillPixelCoord> smart_fill_centerline_dam_cells(
    double x0, double y0, double x1, double y1,
    double nx, double ny,
    double far_depth, double end_extra,
    int32_t min_x, int32_t min_y, int32_t max_x, int32_t max_y
) {
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    const double seg_len = std::hypot(dx, dy);
    if (seg_len < 1e-4) {
        return smart_fill_line_cells(x0, y0, x1, y1, std::max(1.35, 0.5 * far_depth),
                                     min_x, min_y, max_x, max_y);
    }
    const double ux = dx / seg_len;
    const double uy = dy / seg_len;
    double onx = -uy;
    double ony =  ux;
    if (onx * nx + ony * ny < 0.0) {
        onx = -onx;
        ony = -ony;
    }
    const double half_ext  = 0.5 * (std::fabs(onx) + std::fabs(ony));
    const double eff_depth = std::max(far_depth, half_ext + 2.0);
    const double eff_end   = std::max(0.5, end_extra);

    // Tight bounding box covering the 4 corners of the one-sided slab
    const double t_lo = -eff_end - 1.0;
    const double t_hi = seg_len + eff_end + 1.0;
    const double d_lo = -half_ext - 1.0;
    const double d_hi = eff_depth + 1.0;
    const double cx0 = x0 + ux * t_lo + onx * d_lo;
    const double cy0 = y0 + uy * t_lo + ony * d_lo;
    const double cx1 = x0 + ux * t_hi + onx * d_lo;
    const double cy1 = y0 + uy * t_hi + ony * d_lo;
    const double cx2 = x0 + ux * t_lo + onx * d_hi;
    const double cy2 = y0 + uy * t_lo + ony * d_hi;
    const double cx3 = x0 + ux * t_hi + onx * d_hi;
    const double cy3 = y0 + uy * t_hi + ony * d_hi;

    const int32_t bx0 = std::max(min_x, static_cast<int32_t>(std::floor(std::min({ cx0, cx1, cx2, cx3 }))));
    const int32_t bx1 = std::min(max_x - 1, static_cast<int32_t>(std::ceil(std::max({ cx0, cx1, cx2, cx3 }))));
    const int32_t by0 = std::max(min_y, static_cast<int32_t>(std::floor(std::min({ cy0, cy1, cy2, cy3 }))));
    const int32_t by1 = std::min(max_y - 1, static_cast<int32_t>(std::ceil(std::max({ cy0, cy1, cy2, cy3 }))));
    std::vector<SmartFillPixelCoord> out;
    if (bx0 > bx1 || by0 > by1) return out;
    out.reserve(static_cast<size_t>(std::ceil((seg_len + 2.0 * eff_end + 2.0) * (eff_depth + 2.0))));

    for (int32_t y = by0; y <= by1; ++y) {
        const double py = static_cast<double>(y) + 0.5 - y0;
        for (int32_t x = bx0; x <= bx1; ++x) {
            const double px = static_cast<double>(x) + 0.5 - x0;
            const double t_along = px * ux + py * uy;
            if (t_along < -eff_end || t_along > seg_len + eff_end) continue;
            const double d = px * onx + py * ony;
            if (d <= -half_ext || d > eff_depth) continue;

            if (d >= half_ext) {
                out.push_back(SmartFillPixelCoord{ x, y, 1u });
            } else if (t_along >= -0.5 && t_along <= seg_len + 0.5) {
                const double area = smart_fill_pixel_halfplane_area(d, onx, ony);
                if (area <= (0.5 / 253.0)) {
                    out.push_back(SmartFillPixelCoord{ x, y, 1u });
                } else if (area < (252.5 / 253.0)) {
                    const uint8_t m = static_cast<uint8_t>(
                        std::clamp<long>(std::lround(area * 253.0) + 2L, 3L, 254L)
                    );
                    out.push_back(SmartFillPixelCoord{ x, y, m });
                }
            } else if (d >= 0.0) {
                // Anchor tails beyond segment ends strictly on the far side (d >= 0)
                out.push_back(SmartFillPixelCoord{ x, y, 1u });
            }
        }
    }
    return out;
}

// ============================================================================
// Free-draw gap dam (v1.0.4): polyline geometry, watertight one-sided polyline
// rasterizer, drag capture and release-time simplification. Pure and headless-testable.
// ============================================================================

struct SmartFillPolySide {
    double   dist = 1e30;   // distance to the nearest point of the polyline
    int      sign = 0;      // +1 = left of travel (m = (-uy, ux) side), -1 = right
    uint32_t seg  = 0;      // nearest segment index (into the input points)
    double   arc  = 0.0;    // arc length of the nearest point
};

namespace sf_poly_detail {

// Side (+1 left / -1 right) of a point (qx, qy) relative to vertex v whose nearest feature is v.
// Such points lie in the vertex normal cone = outside of the turn. Collinear / reversal: line side of ua.
inline int joint_lr_sign(double uax, double uay, double ubx, double uby, double qx, double qy) noexcept {
    const double turn = uax * uby - uay * ubx;
    if (std::fabs(turn) < 1e-9) {
        return (uax * qy - uay * qx) >= 0.0 ? +1 : -1;
    }
    return (turn > 0.0) ? -1 : +1;
}

struct ClipPoly {
    double x[12]{};
    double y[12]{};
    int    n = 0;
};

// Sutherland-Hodgman clip of a convex polygon by { q : (q - v) . o <= 0 }.
inline void clip_halfplane(const ClipPoly& in, ClipPoly& out, double vx, double vy, double ox, double oy) noexcept {
    out.n = 0;
    for (int i = 0; i < in.n; ++i) {
        const int j = (i + 1 == in.n) ? 0 : i + 1;
        const double di = (in.x[i] - vx) * ox + (in.y[i] - vy) * oy;
        const double dj = (in.x[j] - vx) * ox + (in.y[j] - vy) * oy;
        const bool ii = (di <= 0.0);
        const bool ij = (dj <= 0.0);
        if (ii && out.n < 12) {
            out.x[out.n] = in.x[i];
            out.y[out.n] = in.y[i];
            ++out.n;
        }
        if (ii != ij && out.n < 12) {
            const double t = di / (di - dj);
            out.x[out.n] = in.x[i] + (in.x[j] - in.x[i]) * t;
            out.y[out.n] = in.y[i] + (in.y[j] - in.y[i]) * t;
            ++out.n;
        }
    }
}

inline double poly_area(const ClipPoly& p) noexcept {
    if (p.n < 3) return 0.0;
    double a = 0.0;
    for (int i = 0; i < p.n; ++i) {
        const int j = (i + 1 == p.n) ? 0 : i + 1;
        a += p.x[i] * p.y[j] - p.x[j] * p.y[i];
    }
    return 0.5 * std::fabs(a);
}

// Liang-Barsky: true when segment (ax,ay)-(bx,by) crosses the OPEN pixel square [x,x+1]x[y,y+1]
// with positive length (a segment running exactly along a pixel edge or through a corner does not count).
inline bool segment_hits_open_square(double ax, double ay, double bx, double by, int32_t x, int32_t y) noexcept {
    const double dx = bx - ax;
    const double dy = by - ay;
    const double x0 = static_cast<double>(x);
    const double y0 = static_cast<double>(y);
    double t0 = 0.0;
    double t1 = 1.0;
    const double p[4] = { -dx, dx, -dy, dy };
    const double q[4] = { ax - x0, x0 + 1.0 - ax, ay - y0, y0 + 1.0 - ay };
    for (int k = 0; k < 4; ++k) {
        if (p[k] == 0.0) {
            if (q[k] < 0.0) return false;
            continue;
        }
        const double r = q[k] / p[k];
        if (p[k] < 0.0) {
            if (r > t1) return false;
            if (r > t0) t0 = r;
        } else {
            if (r < t0) return false;
            if (r < t1) t1 = r;
        }
    }
    if ((t1 - t0) * std::hypot(dx, dy) <= 1e-9) return false;
    const double tm = 0.5 * (t0 + t1);
    const double mx = ax + dx * tm;
    const double my = ay + dy * tm;
    return mx > x0 + 1e-9 && mx < x0 + 1.0 - 1e-9 && my > y0 + 1e-9 && my < y0 + 1.0 - 1e-9;
}

inline double point_seg_dist(double px, double py, double ax, double ay, double bx, double by) noexcept {
    const double dx = bx - ax;
    const double dy = by - ay;
    const double l2 = dx * dx + dy * dy;
    double t = 0.0;
    if (l2 > 1e-18) t = std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0, 1.0);
    return std::hypot(px - (ax + dx * t), py - (ay + dy * t));
}

} // namespace sf_poly_detail

inline double smart_fill_polyline_length(const SmartFillDamPt* pts, size_t n_pts) noexcept {
    double s = 0.0;
    if (!pts) return s;
    for (size_t i = 0; i + 1 < n_pts; ++i) {
        s += std::hypot(pts[i + 1].x - pts[i].x, pts[i + 1].y - pts[i].y);
    }
    return s;
}

// Point and unit tangent at arc length s (clamped to [0, length]).
inline void smart_fill_polyline_at(const SmartFillDamPt* pts, size_t n_pts, double s,
                                   double& x, double& y, double& ux, double& uy) noexcept {
    x = 0.0; y = 0.0; ux = 1.0; uy = 0.0;
    if (!pts || n_pts == 0) return;
    x = pts[0].x;
    y = pts[0].y;
    double acc = 0.0;
    for (size_t i = 0; i + 1 < n_pts; ++i) {
        const double dx = pts[i + 1].x - pts[i].x;
        const double dy = pts[i + 1].y - pts[i].y;
        const double len = std::hypot(dx, dy);
        if (len < 1e-12) continue;
        ux = dx / len;
        uy = dy / len;
        if (s <= acc + len) {
            const double t = std::clamp(s - acc, 0.0, len);
            x = pts[i].x + ux * t;
            y = pts[i].y + uy * t;
            return;
        }
        acc += len;
        x = pts[i + 1].x;
        y = pts[i + 1].y;
    }
}

// Nearest-feature side of point q: sign +1 = left (m side), -1 = right. O(n).
// Interior of a segment: line side. Joint: outside of the turn. Free end: the end segment's line side.
inline SmartFillPolySide smart_fill_polyline_side(const SmartFillDamPt* pts, size_t n_pts, double qx, double qy) noexcept {
    SmartFillPolySide best{};
    if (!pts || n_pts == 0) return best;
    double best_d2 = 1e300;
    double cum = 0.0;
    bool   has_prev = false;
    double pux = 1.0, puy = 0.0;
    for (size_t i = 0; i + 1 < n_pts; ++i) {
        const double dx = pts[i + 1].x - pts[i].x;
        const double dy = pts[i + 1].y - pts[i].y;
        const double len = std::hypot(dx, dy);
        if (len < 1e-9) continue;
        const double ux = dx / len;
        const double uy = dy / len;
        const double rx = qx - pts[i].x;
        const double ry = qy - pts[i].y;
        const double t  = rx * ux + ry * uy;
        const double tc = std::clamp(t, 0.0, len);
        const double ex = rx - ux * tc;
        const double ey = ry - uy * tc;
        const double d2 = ex * ex + ey * ey;
        if (d2 < best_d2) {
            int s = 0;
            if (tc > 0.0 && tc < len) {
                s = (ux * ry - uy * rx) >= 0.0 ? +1 : -1;
            } else if (tc <= 0.0) {
                s = has_prev ? sf_poly_detail::joint_lr_sign(pux, puy, ux, uy, rx, ry)
                             : ((ux * ry - uy * rx) >= 0.0 ? +1 : -1);
            } else {
                const double vx = qx - pts[i + 1].x;
                const double vy = qy - pts[i + 1].y;
                bool found = false;
                for (size_t j = i + 1; j + 1 < n_pts; ++j) {
                    const double ndx = pts[j + 1].x - pts[j].x;
                    const double ndy = pts[j + 1].y - pts[j].y;
                    const double nl  = std::hypot(ndx, ndy);
                    if (nl < 1e-9) continue;
                    s = sf_poly_detail::joint_lr_sign(ux, uy, ndx / nl, ndy / nl, vx, vy);
                    found = true;
                    break;
                }
                if (!found) s = (ux * vy - uy * vx) >= 0.0 ? +1 : -1;
            }
            best_d2   = d2;
            best.dist = std::sqrt(d2);
            best.sign = s;
            best.seg  = static_cast<uint32_t>(i);
            best.arc  = cum + tc;
        }
        cum += len;
        has_prev = true;
        pux = ux;
        puy = uy;
    }
    if (best_d2 == 1e300) {
        best.dist = std::hypot(qx - pts[0].x, qy - pts[0].y);
        best.sign = +1;
    }
    return best;
}

// Exact near-side area of pixel [x,x+1)x[y,y+1) at a joint with vertex v and outward unit normals oa, ob:
// near = Ha intersect Hb (is_union = false) or Ha union Hb (true), Hk = { q : (q - v) . ok <= 0 }.
inline double smart_fill_pixel_joint_near_area(double x, double y, double vx, double vy,
                                               double oax, double oay, double obx, double oby, bool is_union) noexcept {
    sf_poly_detail::ClipPoly sq{};
    sq.n = 4;
    sq.x[0] = x;       sq.y[0] = y;
    sq.x[1] = x + 1.0; sq.y[1] = y;
    sq.x[2] = x + 1.0; sq.y[2] = y + 1.0;
    sq.x[3] = x;       sq.y[3] = y + 1.0;
    sf_poly_detail::ClipPoly a{}, ab{};
    sf_poly_detail::clip_halfplane(sq, a, vx, vy, oax, oay);
    sf_poly_detail::clip_halfplane(a, ab, vx, vy, obx, oby);
    const double a_ab = sf_poly_detail::poly_area(ab);
    if (!is_union) return std::clamp(a_ab, 0.0, 1.0);
    sf_poly_detail::ClipPoly b{};
    sf_poly_detail::clip_halfplane(sq, b, vx, vy, obx, oby);
    return std::clamp(sf_poly_detail::poly_area(a) + sf_poly_detail::poly_area(b) - a_ab, 0.0, 1.0);
}

struct SmartFillPolyDamStats {
    uint32_t cells = 0, solid = 0, strip_exact1 = 0, strip_exact2 = 0, strip_sampled = 0;
    uint32_t seal_added = 0, flank_added = 0;      // Pass C additions (expected 0 on sane strokes)
};

namespace sf_poly_detail {

struct PolySeg {
    double px = 0.0, py = 0.0;   // start vertex
    double ux = 1.0, uy = 0.0;   // unit tangent
    double len = 0.0;
    double ox = 0.0, oy = 1.0;   // outward (far) unit normal = side_sign * (-uy, ux)
    double depth = 2.6;          // max(far_depth, half_ext + 2)
};

struct PolyCell {
    double   d2    = 1e300;      // squared distance to the nearest feature
    uint32_t seg   = UINT32_MAX; // nearest segment
    uint32_t hit[3]{};           // segments crossing the open square (index order)
    int8_t   sign  = 0;          // +1 far, -1 near
    uint8_t  flags = 0;          // bit0: emitted, bit1: hit overflow, bit2: far end tail, bit3: nearest is a free end
    uint8_t  n_hit = 0;
    uint8_t  mode  = 0;          // emitted mode
};

// Sparse 32x32 tiles allocated on demand (cost follows arc length, not bounding box).
class PolyCellGrid {
public:
    static constexpr int32_t kShift = 5;
    static constexpr int32_t kSize  = 32;

    PolyCell* get(int32_t x, int32_t y, bool create) {
        const int32_t tx = x >> kShift;
        const int32_t ty = y >> kShift;
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(ty)) << 32) |
                             static_cast<uint64_t>(static_cast<uint32_t>(tx));
        uint32_t ti = UINT32_MAX;
        if (has_last_ && key == last_key_) {
            ti = last_idx_;
        } else {
            auto it = index_.find(key);
            if (it != index_.end()) {
                ti = it->second;
            } else if (create) {
                ti = static_cast<uint32_t>(tiles_.size());
                tiles_.emplace_back(static_cast<size_t>(kSize * kSize));
                tile_x_.push_back(tx);
                tile_y_.push_back(ty);
                index_.emplace(key, ti);
            } else {
                return nullptr;
            }
            last_key_ = key;
            last_idx_ = ti;
            has_last_ = true;
        }
        return &tiles_[ti][static_cast<size_t>(y - (ty << kShift)) * kSize + static_cast<size_t>(x - (tx << kShift))];
    }

    size_t tile_count() const noexcept { return tiles_.size(); }
    int32_t tile_x(size_t i) const noexcept { return tile_x_[i]; }
    int32_t tile_y(size_t i) const noexcept { return tile_y_[i]; }
    std::vector<PolyCell>& tile(size_t i) noexcept { return tiles_[i]; }

private:
    std::vector<std::vector<PolyCell>>     tiles_;
    std::vector<int32_t>                   tile_x_, tile_y_;
    std::unordered_map<uint64_t, uint32_t> index_;
    uint64_t last_key_ = 0ULL;
    uint32_t last_idx_ = 0u;
    bool     has_last_ = false;
};

} // namespace sf_poly_detail

// Watertight one-sided virtual dam along a polyline (free-draw Shift+drag gap line).
// side_sign: +1 -> far (blocked) side is the left normal m = (-uy, ux) of travel; -1 -> the right.
// One nearest-feature signed-distance pass on a sparse scratch grid (round convex joins, exact union area at
// concave joins, zero near-side solid bite, far-side end anchor tails) plus an unconditional 4-connected
// supercover seal. Output cells are unique per pixel and clipped to [min_x, max_x) x [min_y, max_y).
inline std::vector<SmartFillPixelCoord> smart_fill_centerline_polyline_dam_cells(
    const SmartFillDamPt* pts, size_t n_pts, int side_sign,
    double far_depth, double end_extra,
    int32_t min_x, int32_t min_y, int32_t max_x, int32_t max_y,
    SmartFillPolyDamStats* stats = nullptr
) {
    using namespace sf_poly_detail;
    SmartFillPolyDamStats st{};
    std::vector<SmartFillPixelCoord> out;
    if (!pts || n_pts < 2 || min_x >= max_x || min_y >= max_y) {
        if (stats) *stats = st;
        return out;
    }
    const double sigma = (side_sign < 0) ? -1.0 : 1.0;

    // Clean consecutive duplicates; build per-segment geometry.
    std::vector<SmartFillDamPt> v;
    v.reserve(n_pts);
    for (size_t i = 0; i < n_pts; ++i) {
        if (!std::isfinite(pts[i].x) || !std::isfinite(pts[i].y)) continue;
        if (!v.empty() && std::hypot(pts[i].x - v.back().x, pts[i].y - v.back().y) < 1e-6) continue;
        v.push_back(pts[i]);
    }
    if (v.size() < 2) {
        const SmartFillDamPt p = v.empty() ? pts[0] : v[0];
        out = smart_fill_centerline_dam_cells(p.x, p.y, p.x, p.y, 0.0, 1.0, far_depth, end_extra,
                                              min_x, min_y, max_x, max_y);
        st.cells = static_cast<uint32_t>(out.size());
        if (stats) *stats = st;
        return out;
    }
    if (v.size() == 2) {
        // Two-point case: bit-identical to the straight dam.
        const double dx = v[1].x - v[0].x;
        const double dy = v[1].y - v[0].y;
        const double len = std::hypot(dx, dy);
        const double mx = -dy / len;
        const double my =  dx / len;
        out = smart_fill_centerline_dam_cells(v[0].x, v[0].y, v[1].x, v[1].y, sigma * mx, sigma * my,
                                              far_depth, end_extra, min_x, min_y, max_x, max_y);
        st.cells = static_cast<uint32_t>(out.size());
        for (const auto& c : out) if (c.mode == 1u) ++st.solid;
        if (stats) *stats = st;
        return out;
    }

    const size_t ns = v.size() - 1u;
    std::vector<PolySeg> segs(ns);
    for (size_t i = 0; i < ns; ++i) {
        PolySeg& s = segs[i];
        const double dx = v[i + 1].x - v[i].x;
        const double dy = v[i + 1].y - v[i].y;
        s.len = std::hypot(dx, dy);
        s.px = v[i].x;
        s.py = v[i].y;
        s.ux = dx / s.len;
        s.uy = dy / s.len;
        s.ox = sigma * -s.uy;
        s.oy = sigma *  s.ux;
        const double half_ext = 0.5 * (std::fabs(s.ox) + std::fabs(s.oy));
        s.depth = std::max(far_depth, half_ext + 2.0);
    }
    // Joint wedge sign per vertex: +1 far ("convex": far side opens a wedge), -1 near ("concave"), 0 collinear/end.
    std::vector<int8_t> w(ns + 1u, 0);
    std::vector<uint8_t> reversal(ns + 1u, 0u);
    for (size_t k = 1; k < ns; ++k) {
        const double turn = segs[k - 1].ux * segs[k].uy - segs[k - 1].uy * segs[k].ux;
        const double dot  = segs[k - 1].ux * segs[k].ux + segs[k - 1].uy * segs[k].uy;
        if (std::fabs(turn) < 1e-9) {
            w[k] = 0;
            reversal[k] = (dot < 0.0) ? 1u : 0u;
        } else {
            w[k] = (sigma * turn < 0.0) ? int8_t(+1) : int8_t(-1);
        }
    }
    const double eff_end = std::max(0.5, end_extra);

    PolyCellGrid grid;

    // ---- Pass A: nearest feature + hits (per segment capsule) ----
    for (size_t i = 0; i < ns; ++i) {
        const PolySeg& s = segs[i];
        const bool first = (i == 0);
        const bool last  = (i + 1 == ns);
        const double lo  = first ? -eff_end : 0.0;
        const double hi  = last ? s.len + eff_end : s.len;
        const double hlo = first ? -0.5 : 0.0;
        const double hhi = last ? s.len + 0.5 : s.len;
        const double R   = s.depth + 1.0;
        const double R2  = R * R;
        const double ax = s.px + s.ux * lo, ay = s.py + s.uy * lo;
        const double bx = s.px + s.ux * hi, by = s.py + s.uy * hi;
        const double hax = s.px + s.ux * hlo, hay = s.py + s.uy * hlo;
        const double hbx = s.px + s.ux * hhi, hby = s.py + s.uy * hhi;
        const int32_t x0 = std::max(min_x, static_cast<int32_t>(std::floor(std::min(ax, bx) - R - 1.0)));
        const int32_t x1 = std::min(max_x - 1, static_cast<int32_t>(std::ceil(std::max(ax, bx) + R + 1.0)));
        const int32_t y0 = std::max(min_y, static_cast<int32_t>(std::floor(std::min(ay, by) - R - 1.0)));
        const int32_t y1 = std::min(max_y - 1, static_cast<int32_t>(std::ceil(std::max(ay, by) + R + 1.0)));
        for (int32_t y = y0; y <= y1; ++y) {
            const double cy = static_cast<double>(y) + 0.5 - s.py;
            for (int32_t x = x0; x <= x1; ++x) {
                const double cx = static_cast<double>(x) + 0.5 - s.px;
                const double t  = cx * s.ux + cy * s.uy;
                const double d  = cx * s.ox + cy * s.oy;
                const bool may_hit = (std::fabs(d) <= 0.7072) && (t >= hlo - 0.7072) && (t <= hhi + 0.7072) &&
                                     segment_hits_open_square(hax, hay, hbx, hby, x, y);
                // True nearest-feature distance (a free end competes as a point, so a pixel past a square-cut tail
                // can never borrow a joint's far sign); the far-side end tails are a separate straight-dam rule.
                const double e = t - std::clamp(t, 0.0, s.len);
                const double dist2 = d * d + e * e;
                const bool free_end = (first && e < 0.0) || (last && e > 0.0);
                const bool tail = free_end && d >= 0.0 && d <= s.depth && t >= lo && t <= hi;
                const bool in_capsule = (dist2 <= R2) || tail;
                if (!in_capsule && !may_hit) continue;
                PolyCell* c = grid.get(x, y, true);
                if (in_capsule && dist2 < c->d2) {
                    int8_t sg;
                    if (e < 0.0 && w[i] != 0)            sg = w[i];
                    else if (e > 0.0 && w[i + 1] != 0)   sg = w[i + 1];
                    else                                 sg = (d >= 0.0) ? int8_t(+1) : int8_t(-1);
                    c->d2    = dist2;
                    c->seg   = static_cast<uint32_t>(i);
                    c->sign  = sg;
                    c->flags = static_cast<uint8_t>((c->flags & ~12u) | (tail ? 4u : 0u) | (free_end ? 8u : 0u));
                }
                if (may_hit) {
                    if (c->n_hit < 3u) {
                        c->hit[c->n_hit++] = static_cast<uint32_t>(i);
                    } else {
                        c->flags |= 2u;
                    }
                }
            }
        }
    }

    // Nearest-feature far(+1)/near(-1) sign of a sample point over a candidate segment set.
    auto local_sign = [&](double qx, double qy, const uint32_t* cand, int nc) noexcept -> int {
        double bd2 = 1e300;
        int sg = 0;
        for (int ci = 0; ci < nc; ++ci) {
            const uint32_t j = cand[ci];
            const PolySeg& s = segs[j];
            const double rx = qx - s.px;
            const double ry = qy - s.py;
            const double t  = rx * s.ux + ry * s.uy;
            const double d  = rx * s.ox + ry * s.oy;
            const double tc = std::clamp(t, 0.0, s.len);
            const double e  = t - tc;
            const double d2 = d * d + e * e;
            if (d2 < bd2) {
                bd2 = d2;
                if (e < 0.0 && w[j] != 0)            sg = w[j];
                else if (e > 0.0 && w[j + 1] != 0)   sg = w[j + 1];
                else                                 sg = (d >= 0.0) ? +1 : -1;
            }
        }
        return sg;
    };

    auto sampled_near_area = [&](int32_t x, int32_t y, const PolyCell& c) noexcept -> double {
        uint32_t cand[16];
        int nc = 0;
        auto add = [&](int64_t j) noexcept {
            if (j < 0 || j >= static_cast<int64_t>(ns) || nc >= 16) return;
            for (int k = 0; k < nc; ++k) if (cand[k] == static_cast<uint32_t>(j)) return;
            cand[nc++] = static_cast<uint32_t>(j);
        };
        for (uint8_t h = 0; h < c.n_hit; ++h) {
            add(static_cast<int64_t>(c.hit[h]));
            add(static_cast<int64_t>(c.hit[h]) - 1);
            add(static_cast<int64_t>(c.hit[h]) + 1);
        }
        if (c.seg != UINT32_MAX) {
            add(static_cast<int64_t>(c.seg));
            add(static_cast<int64_t>(c.seg) - 1);
            add(static_cast<int64_t>(c.seg) + 1);
        }
        if ((c.flags & 2u) != 0u) {
            // Overflow: more than 3 segments cross this pixel. Scan every segment near it.
            for (size_t j = 0; j < ns && nc < 16; ++j) {
                const double dd = point_seg_dist(static_cast<double>(x) + 0.5, static_cast<double>(y) + 0.5,
                                                 segs[j].px, segs[j].py,
                                                 segs[j].px + segs[j].ux * segs[j].len,
                                                 segs[j].py + segs[j].uy * segs[j].len);
                if (dd <= 1.5) add(static_cast<int64_t>(j));
            }
        }
        // 16 rows; each row is split exactly at the candidate segments (and the free-end line extensions)
        // and every piece is classified at its midpoint by the nearest-feature sign.
        const double x0 = static_cast<double>(x);
        double near_len = 0.0;
        double xs[2 * 16 + 2];
        for (int r = 0; r < 16; ++r) {
            const double qy = static_cast<double>(y) + (static_cast<double>(r) + 0.5) / 16.0;
            int nx = 0;
            xs[nx++] = x0;
            xs[nx++] = x0 + 1.0;
            for (int ci = 0; ci < nc; ++ci) {
                const PolySeg& s = segs[cand[ci]];
                const double lo = (cand[ci] == 0u) ? -4.0 : 0.0;
                const double hi = (cand[ci] + 1u == ns) ? s.len + 4.0 : s.len;
                const double ay = s.py + s.uy * lo;
                const double by = s.py + s.uy * hi;
                if ((ay - qy) * (by - qy) > 0.0 || ay == by) continue;
                const double t  = (qy - ay) / (by - ay);
                const double ax = s.px + s.ux * lo;
                const double bx = s.px + s.ux * hi;
                const double xi = ax + (bx - ax) * t;
                if (xi > x0 && xi < x0 + 1.0 && nx < static_cast<int>(sizeof(xs) / sizeof(xs[0]))) xs[nx++] = xi;
            }
            std::sort(xs, xs + nx);
            for (int k = 0; k + 1 < nx; ++k) {
                const double a = xs[k];
                const double b = xs[k + 1];
                if (b - a <= 1e-12) continue;
                if (local_sign(0.5 * (a + b), qy, cand, nc) < 0) near_len += (b - a);
            }
        }
        return std::clamp(near_len / 16.0, 0.0, 1.0);
    };

    auto halfplane_area_seg = [&](int32_t x, int32_t y, size_t i) noexcept -> double {
        const PolySeg& s = segs[i];
        const double d = (static_cast<double>(x) + 0.5 - s.px) * s.ox + (static_cast<double>(y) + 0.5 - s.py) * s.oy;
        return smart_fill_pixel_halfplane_area(d, s.ox, s.oy);
    };

    // Exact joint area at vertex k (between segments k-1 and k), or a negative value when not applicable.
    auto joint_area = [&](int32_t x, int32_t y, size_t k) noexcept -> double {
        if (k == 0 || k >= ns) return -1.0;
        if (reversal[k] != 0u) return -1.0;
        if (segs[k - 1].len < 1.5 || segs[k].len < 1.5) return -1.0;
        if (w[k] == 0) return halfplane_area_seg(x, y, k);
        return smart_fill_pixel_joint_near_area(static_cast<double>(x), static_cast<double>(y),
                                                v[k].x, v[k].y,
                                                segs[k - 1].ox, segs[k - 1].oy, segs[k].ox, segs[k].oy,
                                                w[k] < 0);
    };

    auto emit = [&](PolyCell& c, uint8_t mode) noexcept {
        c.flags |= 1u;
        c.mode = mode;
    };

    // ---- Pass B: classify and emit (per touched cell) ----
    for (size_t ti = 0; ti < grid.tile_count(); ++ti) {
        auto& tile = grid.tile(ti);
        const int32_t bx0 = grid.tile_x(ti) << PolyCellGrid::kShift;
        const int32_t by0 = grid.tile_y(ti) << PolyCellGrid::kShift;
        for (int32_t ly = 0; ly < PolyCellGrid::kSize; ++ly) {
            for (int32_t lx = 0; lx < PolyCellGrid::kSize; ++lx) {
                PolyCell& c = tile[static_cast<size_t>(ly) * PolyCellGrid::kSize + static_cast<size_t>(lx)];
                if (c.n_hit == 0u && c.seg == UINT32_MAX) continue;
                const int32_t x = bx0 + lx;
                const int32_t y = by0 + ly;
                if (c.n_hit > 0u) {
                    double area = -1.0;
                    if ((c.flags & 2u) == 0u) {
                        if (c.n_hit == 1u) {
                            const size_t i = c.hit[0];
                            const double pcx = static_cast<double>(x) + 0.5;
                            const double pcy = static_cast<double>(y) + 0.5;
                            const double ds = std::hypot(pcx - v[i].x, pcy - v[i].y);
                            const double de = std::hypot(pcx - v[i + 1].x, pcy - v[i + 1].y);
                            const bool js = (i > 0) && (ds <= 2.0);          // interior joint near the start
                            const bool je = (i + 1 < ns) && (de <= 2.0);     // interior joint near the end
                            if (!js && !je) {
                                area = halfplane_area_seg(x, y, i);
                                ++st.strip_exact1;
                            } else if (js != je) {
                                area = joint_area(x, y, js ? i : i + 1);
                                if (area >= 0.0) ++st.strip_exact1;
                            }
                        } else if (c.n_hit == 2u && c.hit[1] == c.hit[0] + 1u) {
                            area = joint_area(x, y, c.hit[1]);
                            if (area >= 0.0) ++st.strip_exact2;
                        }
                    }
                    if (area < 0.0) {
                        area = sampled_near_area(x, y, c);
                        ++st.strip_sampled;
                    }
                    const uint8_t mode = (area <= (0.5 / 253.0))
                        ? uint8_t(1u)
                        : static_cast<uint8_t>(std::clamp<long>(std::lround(area * 253.0) + 2L, 3L, 254L));
                    emit(c, mode);
                } else {
                    const bool free_end = (c.flags & 8u) != 0u;
                    const bool tail     = (c.flags & 4u) != 0u;
                    if (tail || (!free_end && c.sign > 0 && c.d2 <= segs[c.seg].depth * segs[c.seg].depth)) {
                        emit(c, 1u);
                    }
                }
            }
        }
    }

    // ---- Pass C: unconditional 4-connected supercover seal ----
    bool    have_prev = false;
    int32_t prev_x = 0, prev_y = 0;
    auto in_bounds = [&](int32_t x, int32_t y) noexcept {
        return x >= min_x && x < max_x && y >= min_y && y < max_y;
    };
    auto seal_pixel = [&](int32_t x, int32_t y, bool flank) {
        if (!in_bounds(x, y)) return;
        PolyCell* c = grid.get(x, y, true);
        if ((c->flags & 1u) != 0u) return;
        if (flank) {
            emit(*c, 1u);
            ++st.flank_added;
        } else {
            emit(*c, (c->sign > 0) ? uint8_t(1u) : uint8_t(254u));
            ++st.seal_added;
        }
    };
    auto cell_sign = [&](int32_t x, int32_t y) -> int {
        if (!in_bounds(x, y)) return 0;
        const PolyCell* c = grid.get(x, y, false);
        if (!c) return 0;
        if ((c->flags & 1u) != 0u) return 2;   // already a barrier: best flank choice
        return c->sign;
    };
    auto visit = [&](int32_t x, int32_t y) {
        if (have_prev) {
            if (x == prev_x && y == prev_y) return;
            // Connect with a 4-connected staircase (diagonal steps at joints / corner crossings).
            int32_t cx = prev_x, cy = prev_y;
            int guard = 0;
            while ((std::abs(x - cx) + std::abs(y - cy)) > 1 && guard++ < 64) {
                const int32_t sx = (x > cx) ? 1 : ((x < cx) ? -1 : 0);
                const int32_t sy = (y > cy) ? 1 : ((y < cy) ? -1 : 0);
                int32_t nx = cx, ny = cy;
                if (sx != 0 && sy != 0) {
                    const int a = cell_sign(cx + sx, cy);
                    const int b = cell_sign(cx, cy + sy);
                    if (b > a) ny += sy; else nx += sx;
                } else if (sx != 0) {
                    nx += sx;
                } else {
                    ny += sy;
                }
                seal_pixel(nx, ny, true);
                cx = nx;
                cy = ny;
            }
        }
        seal_pixel(x, y, false);
        have_prev = true;
        prev_x = x;
        prev_y = y;
    };
    for (size_t i = 0; i < ns; ++i) {
        const PolySeg& s = segs[i];
        const double slo = (i == 0) ? -0.5 : 0.0;
        const double shi = (i + 1 == ns) ? s.len + 0.5 : s.len;
        // Walk strictly inside the segment (a lattice endpoint does not claim the next pixel) and nudge toward the
        // far side so edge-aligned segments visit the far row. The along-offset dominates the nudge, so a joint's
        // first cell lies on the segment itself, never on the other segment's near side.
        const double along = std::min(1e-5, 0.25 * (shi - slo));
        const double nudge = 1e-7;
        const double sxp  = s.px + s.ux * (slo + along) + s.ox * nudge;
        const double syp  = s.py + s.uy * (slo + along) + s.oy * nudge;
        const double exp_ = s.px + s.ux * (shi - along) + s.ox * nudge;
        const double eyp  = s.py + s.uy * (shi - along) + s.oy * nudge;
        int32_t ix = static_cast<int32_t>(std::floor(sxp));
        int32_t iy = static_cast<int32_t>(std::floor(syp));
        const int32_t ex = static_cast<int32_t>(std::floor(exp_));
        const int32_t ey = static_cast<int32_t>(std::floor(eyp));
        const double dx = exp_ - sxp;
        const double dy = eyp - syp;
        const int32_t step_x = (dx > 0.0) ? 1 : -1;
        const int32_t step_y = (dy > 0.0) ? 1 : -1;
        const double inf = 1e300;
        double t_max_x = inf, t_max_y = inf, t_dx = inf, t_dy = inf;
        if (std::fabs(dx) > 1e-12) {
            t_dx = 1.0 / std::fabs(dx);
            t_max_x = ((dx > 0.0) ? (static_cast<double>(ix) + 1.0 - sxp) : (sxp - static_cast<double>(ix))) * t_dx;
        }
        if (std::fabs(dy) > 1e-12) {
            t_dy = 1.0 / std::fabs(dy);
            t_max_y = ((dy > 0.0) ? (static_cast<double>(iy) + 1.0 - syp) : (syp - static_cast<double>(iy))) * t_dy;
        }
        visit(ix, iy);
        int64_t steps = static_cast<int64_t>(std::abs(ex - ix)) + static_cast<int64_t>(std::abs(ey - iy));
        while (steps-- > 0) {
            if (ix == ex) {
                iy += (ey > iy) ? 1 : -1; t_max_y += t_dy;
            } else if (iy == ey) {
                ix += (ex > ix) ? 1 : -1; t_max_x += t_dx;
            } else if (t_max_x < t_max_y) {
                ix += step_x; t_max_x += t_dx;
            } else {
                iy += step_y; t_max_y += t_dy;
            }
            visit(ix, iy);
        }
    }

    // ---- Output ----
    for (size_t ti = 0; ti < grid.tile_count(); ++ti) {
        auto& tile = grid.tile(ti);
        const int32_t bx0 = grid.tile_x(ti) << PolyCellGrid::kShift;
        const int32_t by0 = grid.tile_y(ti) << PolyCellGrid::kShift;
        for (int32_t ly = 0; ly < PolyCellGrid::kSize; ++ly) {
            for (int32_t lx = 0; lx < PolyCellGrid::kSize; ++lx) {
                const PolyCell& c = tile[static_cast<size_t>(ly) * PolyCellGrid::kSize + static_cast<size_t>(lx)];
                if ((c.flags & 1u) == 0u) continue;
                const int32_t x = bx0 + lx;
                const int32_t y = by0 + ly;
                if (!in_bounds(x, y)) continue;
                out.push_back(SmartFillPixelCoord{ x, y, c.mode });
                if (c.mode == 1u) ++st.solid;
            }
        }
    }
    st.cells = static_cast<uint32_t>(out.size());
    if (stats) *stats = st;
    return out;
}

// Iterative Ramer-Douglas-Peucker with an explicit stack (clamped segment distance, endpoints kept exactly).
inline std::vector<SmartFillDamPt> smart_fill_rdp_simplify(const std::vector<SmartFillDamPt>& pts, double eps) {
    const size_t n = pts.size();
    if (n <= 2u) return pts;
    std::vector<uint8_t> keep(n, 0u);
    keep[0] = 1u;
    keep[n - 1] = 1u;
    std::vector<std::pair<size_t, size_t>> stack;
    stack.emplace_back(0u, n - 1);
    while (!stack.empty()) {
        const auto [a, b] = stack.back();
        stack.pop_back();
        if (b <= a + 1u) continue;
        double best = -1.0;
        size_t idx = a;
        for (size_t k = a + 1; k < b; ++k) {
            const double d = sf_poly_detail::point_seg_dist(pts[k].x, pts[k].y, pts[a].x, pts[a].y, pts[b].x, pts[b].y);
            if (d > best) {
                best = d;
                idx = k;
            }
        }
        if (best > eps) {
            keep[idx] = 1u;
            stack.emplace_back(a, idx);
            stack.emplace_back(idx, b);
        }
    }
    std::vector<SmartFillDamPt> out;
    out.reserve(n);
    for (size_t k = 0; k < n; ++k) if (keep[k]) out.push_back(pts[k]);
    return out;
}

// Release-time cleanup of a captured free-draw dam stroke. In: raw captured points (canvas px).
// Out: cleaned polyline (>= 3 points). Returns false -> the caller uses the classic straight dam.
// view_scale = client px per canvas px at the stroke.
inline bool smart_fill_finalize_dam_polyline(std::vector<SmartFillDamPt>& pts, double view_scale) noexcept {
    try {
        const double z = (std::isfinite(view_scale) && view_scale > 1e-3) ? view_scale : 1e-3;
        // 1. Drop non-finite and consecutive near-duplicate points.
        std::vector<SmartFillDamPt> raw;
        raw.reserve(pts.size());
        for (const auto& p : pts) {
            if (!std::isfinite(p.x) || !std::isfinite(p.y)) continue;
            if (!raw.empty() && std::hypot(p.x - raw.back().x, p.y - raw.back().y) < 1e-3) continue;
            raw.push_back(p);
        }
        if (raw.size() < 3u) return false;
        // 2. Straight test against the clamped first-last segment (an out-and-back stroke does not pass).
        const double eps_line = std::clamp(1.5 / z, 0.75, 6.0);
        bool straight = true;
        for (const auto& p : raw) {
            if (sf_poly_detail::point_seg_dist(p.x, p.y, raw.front().x, raw.front().y, raw.back().x, raw.back().y) > eps_line) {
                straight = false;
                break;
            }
        }
        if (straight) return false;
        // 3 + 5. RDP (0.75 client px), capped at 512 points.
        double eps = std::clamp(0.75 / z, 0.35, 4.0);
        std::vector<SmartFillDamPt> out = smart_fill_rdp_simplify(raw, eps);
        for (int round = 0; out.size() > 512u && round < 6; ++round) {
            eps *= 1.5;
            out = smart_fill_rdp_simplify(raw, eps);
        }
        if (out.size() > 512u) {
            std::vector<SmartFillDamPt> dec;
            const size_t stride = (out.size() + 510u) / 511u;
            for (size_t i = 0; i + 1 < out.size(); i += stride) dec.push_back(out[i]);
            dec.push_back(out.back());
            out.swap(dec);
        }
        // 4. Spur removal: a turn sharper than 150 deg whose shorter arm is < 3 canvas px.
        for (bool changed = true; changed && out.size() >= 3u;) {
            changed = false;
            for (size_t k = 1; k + 1 < out.size(); ++k) {
                const double ax = out[k].x - out[k - 1].x, ay = out[k].y - out[k - 1].y;
                const double bx = out[k + 1].x - out[k].x, by = out[k + 1].y - out[k].y;
                const double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
                if (la < 1e-9 || lb < 1e-9) {
                    out.erase(out.begin() + static_cast<std::ptrdiff_t>(k));
                    changed = true;
                    break;
                }
                const double cs = (ax * bx + ay * by) / (la * lb);
                if (cs < -0.866 && std::min(la, lb) < 3.0) {
                    out.erase(out.begin() + static_cast<std::ptrdiff_t>(k));
                    changed = true;
                    break;
                }
            }
        }
        // 6. Auto-close a lasso into a ring.
        if (out.size() >= 3u) {
            const double close_tol = std::max(1.5, 6.0 / z);
            const double gap = std::hypot(out.back().x - out.front().x, out.back().y - out.front().y);
            const double arc = smart_fill_polyline_length(out.data(), out.size());
            if (gap <= close_tol && arc > 4.0 * close_tol) {
                if (gap > 1e-3) out.push_back(out.front());
                else out.back() = out.front();
            }
        }
        // 7.
        if (out.size() < 3u) return false;
        pts.swap(out);
        return true;
    } catch (...) {
        return false;
    }
}

// Pure, headless-testable point capture for one free-draw Shift+drag (UI thread only).
struct SmartFillFreehandCapture {
    static constexpr size_t   kMaxPts          = 1024;
    static constexpr double   kMinStepClientPx = 3.0;
    static constexpr double   kMinStepCanvasPx = 0.75;
    static constexpr uint64_t kSrcFailoverMs   = 60ULL;
    enum class Src : uint8_t { None = 0, Wintab = 1, Mouse = 2, Pointer = 3 };   // value = priority

    bool     enabled          = false;   // latched at press: Dam && ext.smart_fill_freehand_dam
    Src      src              = Src::None;
    uint64_t src_last_ms      = 0ULL;
    double   step_client_px   = kMinStepClientPx;   // doubles on every 2:1 compaction
    double   start_wx = 0.0, start_wy = 0.0;
    double   last_wx  = 0.0, last_wy  = 0.0;        // client coords of the last accepted point
    double   max_excursion_px = 0.0;                // max client distance from start (click vs drag)
    std::vector<SmartFillDamPt> pts;

    void reset() noexcept {
        enabled          = false;
        src              = Src::None;
        src_last_ms      = 0ULL;
        step_client_px   = kMinStepClientPx;
        start_wx = start_wy = 0.0;
        last_wx  = last_wy  = 0.0;
        max_excursion_px = 0.0;
        pts.clear();
    }

    void begin(bool on, Src s, double wx, double wy, double cx, double cy, uint64_t now_ms) {
        reset();
        enabled     = on;
        src         = s;
        src_last_ms = now_ms;
        start_wx = last_wx = wx;
        start_wy = last_wy = wy;
        if (enabled) {
            pts.reserve(64);
            pts.push_back(SmartFillDamPt{ cx, cy });
        }
    }

    void compact() {
        if (pts.size() < 3u) return;
        std::vector<SmartFillDamPt> k;
        k.reserve(pts.size() / 2u + 2u);
        k.push_back(pts.front());
        for (size_t i = 2; i + 1 < pts.size(); i += 2) k.push_back(pts[i]);
        k.push_back(pts.back());
        pts.swap(k);
        step_client_px *= 2.0;
    }

    // Returns true when the point was appended.
    bool add(Src s, double wx, double wy, double cx, double cy, uint64_t now_ms) {
        max_excursion_px = std::max(max_excursion_px, std::hypot(wx - start_wx, wy - start_wy));
        if (!enabled || pts.empty()) return false;
        if (s != src) {
            if (static_cast<uint8_t>(s) > static_cast<uint8_t>(src) || now_ms - src_last_ms > kSrcFailoverMs) {
                src = s;   // upgrade, or failover from a silent source
            } else {
                return false;   // lower-priority duplicate stream
            }
        }
        src_last_ms = now_ms;
        if (std::hypot(wx - last_wx, wy - last_wy) < step_client_px) return false;
        if (std::hypot(cx - pts.back().x, cy - pts.back().y) < kMinStepCanvasPx) return false;
        if (pts.size() >= kMaxPts) compact();
        pts.push_back(SmartFillDamPt{ cx, cy });
        last_wx = wx;
        last_wy = wy;
        return true;
    }

    // Forces the release point in as the final point.
    void finish(double wx, double wy, double cx, double cy) {
        max_excursion_px = std::max(max_excursion_px, std::hypot(wx - start_wx, wy - start_wy));
        if (!enabled || pts.empty()) return;
        if (std::hypot(cx - pts.back().x, cy - pts.back().y) <= 1e-6) return;
        if (pts.size() >= kMaxPts) compact();
        pts.push_back(SmartFillDamPt{ cx, cy });
        last_wx = wx;
        last_wy = wy;
    }
};

// Sparse tile-backed virtual barrier/opening map (0=untouched, 1=solid dam, 2=open, 3..254=subpixel dam edge)
class SmartFillOverrideGrid {
public:
    static constexpr int32_t kTileShift = 8;
    static constexpr int32_t kTileSize  = 256;

    void clear() noexcept {
        tiles_.clear();
        has_any_ = false;
    }

    bool empty() const noexcept { return !has_any_; }

    void rebuild_from_ops(const std::vector<SmartFillVirtualOp>& ops, int32_t bounds_x, int32_t bounds_y) {
        clear();
        for (const auto& op : ops) {
            const uint8_t def_v = (op.kind == SmartFillOpKind::Dam) ? 1u : 2u;
            for (const auto& c : op.cells) {
                const int32_t lx = c.x - bounds_x;
                const int32_t ly = c.y - bounds_y;
                if (lx < 0 || ly < 0) continue;
                const uint8_t v = (c.mode != 0u) ? c.mode : def_v;
                if (op.kind == SmartFillOpKind::Dam) {
                    set_local_dam(lx, ly, v);
                } else {
                    set_local(lx, ly, v);
                }
            }
        }
    }

    void set_local_dam(int32_t lx, int32_t ly, uint8_t v) {
        const int32_t tx = (lx >> kTileShift) << kTileShift;
        const int32_t ty = (ly >> kTileShift) << kTileShift;
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(ty)) << 32) |
                             static_cast<uint64_t>(static_cast<uint32_t>(tx));
        auto& vec = tiles_[key];
        if (vec.empty()) vec.assign(kTileSize * kTileSize, 0u);
        uint8_t& slot = vec[static_cast<size_t>(ly - ty) * kTileSize + static_cast<size_t>(lx - tx)];
        if (slot == 0u || slot == 2u || v == 1u) {
            slot = v;
        } else if (slot >= 3u && v >= 3u) {
            slot = std::min(slot, v);
        }
        has_any_ = true;
    }

    void set_local(int32_t lx, int32_t ly, uint8_t v) {
        const int32_t tx = (lx >> kTileShift) << kTileShift;
        const int32_t ty = (ly >> kTileShift) << kTileShift;
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(ty)) << 32) |
                             static_cast<uint64_t>(static_cast<uint32_t>(tx));
        auto& vec = tiles_[key];
        if (vec.empty()) vec.assign(kTileSize * kTileSize, 0u);
        vec[static_cast<size_t>(ly - ty) * kTileSize + static_cast<size_t>(lx - tx)] = v;
        has_any_ = true;
    }

    std::optional<std::vector<uint8_t>> read_tile(int32_t tx, int32_t ty, int32_t tw, int32_t th) const {
        if (!has_any_) return std::nullopt;
        const int32_t btx = (tx >> kTileShift) << kTileShift;
        const int32_t bty = (ty >> kTileShift) << kTileShift;
        // Fast path: aligned 256x256 tile
        if (tx == btx && ty == bty && tw <= kTileSize && th <= kTileSize) {
            const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(bty)) << 32) |
                                 static_cast<uint64_t>(static_cast<uint32_t>(btx));
            auto it = tiles_.find(key);
            if (it == tiles_.end()) return std::nullopt;
            if (tw == kTileSize && th == kTileSize) return it->second;
            std::vector<uint8_t> out(static_cast<size_t>(tw) * static_cast<size_t>(th), 0u);
            for (int32_t y = 0; y < th; ++y) {
                std::memcpy(out.data() + static_cast<size_t>(y) * tw,
                            it->second.data() + static_cast<size_t>(y) * kTileSize,
                            static_cast<size_t>(tw));
            }
            return out;
        }
        // General unaligned tile fallback (for small tileSize unit tests)
        bool any = false;
        std::vector<uint8_t> out(static_cast<size_t>(tw) * static_cast<size_t>(th), 0u);
        for (int32_t y = 0; y < th; ++y) {
            const int32_t ly = ty + y;
            const int32_t kty = (ly >> kTileShift) << kTileShift;
            for (int32_t x = 0; x < tw; ++x) {
                const int32_t lx = tx + x;
                const int32_t ktx = (lx >> kTileShift) << kTileShift;
                const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(kty)) << 32) |
                                     static_cast<uint64_t>(static_cast<uint32_t>(ktx));
                auto it = tiles_.find(key);
                if (it != tiles_.end()) {
                    const uint8_t v = it->second[static_cast<size_t>(ly - kty) * kTileSize + static_cast<size_t>(lx - ktx)];
                    if (v != 0u) {
                        out[static_cast<size_t>(y) * tw + static_cast<size_t>(x)] = v;
                        any = true;
                    }
                }
            }
        }
        if (!any) return std::nullopt;
        return out;
    }

private:
    std::unordered_map<uint64_t, std::vector<uint8_t>> tiles_;
    bool has_any_ = false;
};

// ============================================================================
// Pure Bottleneck Leak & Blocked-Pinch Detector (O(N) 5-Bucket Widest-Path)
// Smart Fill interactive leak dam / let-through overlay geometry & hit-testing
// ============================================================================
struct SmartFillAnalysisResult {
    std::vector<SmartFillLeakPin>  leak_pins;
    std::vector<SmartFillPinchPin> pinch_pins;
    uint64_t                       filled_pixels    = 0ULL;
    uint32_t                       specks_sanitized = 0u;
    uint16_t                       chosen_thresh    = 0u;
    uint8_t                        phase_used       = 0u; // bit0=Phase3, bit1=Phase4
    bool                           border_leaked    = false;
    bool                           border_sealed    = false;
};

// Merge per-pocket gap analysis results across a multi-pocket drag-to-fill session.
// Prioritizes border-leaking pockets ahead of enclosed pockets, preserves each pin's
// owning pocket_idx for throat-side seed recovery, and deduplicates near-identical pins.
inline SmartFillAnalysisResult merge_smart_fill_analysis_results(
    std::span<const SmartFillAnalysisResult> parts,
    size_t max_pins = 64u
) {
    SmartFillAnalysisResult out{};
    if (parts.empty()) return out;
    if (parts.size() == 1u) {
        out = parts[0];
        for (auto& p : out.leak_pins) p.pocket_idx = 0u;
        return out;
    }

    constexpr double kDupDist2 = 16.0; // 4.0 px dedup radius
    auto append_pocket_pins = [&](size_t idx) {
        const auto& src = parts[idx];
        for (const auto& pin : src.leak_pins) {
            if (out.leak_pins.size() >= max_pins) break;
            const double px = pin.center_x();
            const double py = pin.center_y();
            bool dup = false;
            for (const auto& ex : out.leak_pins) {
                const double dx = ex.center_x() - px;
                const double dy = ex.center_y() - py;
                if (dx * dx + dy * dy <= kDupDist2) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                SmartFillLeakPin copy = pin;
                copy.pocket_idx = static_cast<uint32_t>(idx);
                out.leak_pins.push_back(std::move(copy));
            }
        }
        for (const auto& pp : src.pinch_pins) {
            if (out.pinch_pins.size() >= max_pins) break;
            bool dup = false;
            for (const auto& ex : out.pinch_pins) {
                const double dx = ex.x - pp.x;
                const double dy = ex.y - pp.y;
                if (dx * dx + dy * dy <= kDupDist2) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out.pinch_pins.push_back(pp);
            }
        }
    };

    // Pass 1: aggregate totals & prioritize border-leaking pockets first
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& src = parts[i];
        out.filled_pixels    += src.filled_pixels;
        out.specks_sanitized += src.specks_sanitized;
        out.chosen_thresh     = std::max(out.chosen_thresh, src.chosen_thresh);
        out.phase_used       |= src.phase_used;
        out.border_leaked     = out.border_leaked || src.border_leaked;
        out.border_sealed     = out.border_sealed || src.border_sealed;
        if (src.border_leaked) {
            append_pocket_pins(i);
        }
    }
    // Pass 2: include non-border pockets' internal suggestions ONLY when no pocket
    // currently has an active border leak with actionable gap pins. Showing closed
    // pockets' internal bottlenecks during a 4K canvas flood creates decoy pins
    // right along the drag boundary that do not stop the leak when clicked.
    if (!out.border_leaked || out.leak_pins.empty()) {
        for (size_t i = 0; i < parts.size(); ++i) {
            if (!parts[i].border_leaked) {
                append_pocket_pins(i);
            }
        }
    }
    return out;
}

struct NarrowCutResult {
    double len        = 99.0;
    double ux         = 1.0;
    double uy         = 0.0;
    double e0         = 1.0;
    double e1         = 1.0;
    bool   hit_wall_0 = false;
    bool   hit_wall_1 = false;
    bool   valid      = false;
};

// Cast rays across open interior `is_open` from (cx, cy).
// Rejects cuts that only hit active-box borders on both ends (no real ink wall)
// and prefers cuts roughly perpendicular to the local flow tangent (fx, fy).
// When `max_ray > 64`, uses 64 angles plus fine local refinement so thin 1-2px
// stroke tips across wide (150..512px) gaps are hit accurately.
inline NarrowCutResult smart_fill_narrow_cut_open(
    const uint8_t* is_open, int32_t w, int32_t h,
    double cx, double cy, double max_ray,
    double fx = 0.0, double fy = 0.0, bool enforce_perp = false,
    double q_step = 0.5, bool require_both_walls = false,
    double max_perp_dot = 0.72
) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    const double step = std::max(0.5, q_step);
    const double flen = std::hypot(fx, fy);
    const bool use_flow = enforce_perp && (flen > 1e-4);
    const double nfx = use_flow ? (fx / flen) : 0.0;
    const double nfy = use_flow ? (fy / flen) : 0.0;
    const int n_angles = (max_ray > 80.0) ? 64 : 32;

    auto eval_angle = [&](double th, bool check_perp, NarrowCutResult& best, double& best_th) noexcept {
        const double ux = std::cos(th);
        const double uy = std::sin(th);
        if (check_perp && std::fabs(ux * nfx + uy * nfy) > max_perp_dot) return;
        auto ray = [&](double sg, bool& out_hit_wall, bool& out_hit_any) noexcept -> double {
            out_hit_wall = false;
            out_hit_any  = false;
            double q = 0.5;
            for (; q <= max_ray; q += step) {
                const int32_t xx = static_cast<int32_t>(std::floor(cx + ux * q * sg));
                const int32_t yy = static_cast<int32_t>(std::floor(cy + uy * q * sg));
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) {
                    out_hit_any = true;
                    break;
                }
                if (is_open[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)] == 0u) {
                    out_hit_wall = true;
                    out_hit_any  = true;
                    break;
                }
            }
            return q;
        };
        bool hw0 = false, ha0 = false, hw1 = false, ha1 = false;
        const double e0 = ray(-1.0, hw0, ha0);
        const double e1 = ray( 1.0, hw1, ha1);
        if (require_both_walls) {
            if (!hw0 || !hw1) return;
        } else {
            // Must hit at least one real ink wall and terminate on both ends (no open-air floating stubs,
            // and never match a fake 2px cut across an active-box corner where both ends are OOB!).
            if (!ha0 || !ha1 || (!hw0 && !hw1)) return;
        }
        const double len = e0 + e1;
        // Mild preference for two-wall cuts over 1-wall + canvas-edge cuts when nearly tied
        const double score = len + ((hw0 && hw1) ? 0.0 : 0.75);
        const double best_score = best.valid ? (best.len + ((best.hit_wall_0 && best.hit_wall_1) ? 0.0 : 0.75)) : 1e9;
        if (score < best_score) {
            best = NarrowCutResult{ len, ux, uy, e0, e1, hw0, hw1, true };
            best_th = th;
        }
    };

    auto run_search = [&](bool check_perp) noexcept -> NarrowCutResult {
        NarrowCutResult best{};
        best.len = 1e9;
        double best_th = 0.0;
        const double dth = kPi / static_cast<double>(n_angles);
        for (int a = 0; a < n_angles; ++a) {
            eval_angle(static_cast<double>(a) * dth, check_perp, best, best_th);
        }
        // Local fine angular refinement on wide cuts so thin 1-2px tips are hit dead-on
        if (best.valid && max_ray > 64.0) {
            const double center_th = best_th;
            const double fine_step = dth * 0.2;
            for (int k = -4; k <= 4; ++k) {
                if (k == 0) continue;
                eval_angle(center_th + static_cast<double>(k) * fine_step, check_perp, best, best_th);
            }
        }
        return best;
    };

    if (use_flow) {
        NarrowCutResult r = run_search(true);
        if (r.valid) return r;
    }
    return run_search(false);
}

// Distinguishes genuine enclosed lineart gaps (endpoint-to-endpoint, T-junction,
// thick-stroke break) from long constant-width corridors (e.g. a 40x60 dumbbell neck).
// A true lineart gap flares open substantially on BOTH sides within a short distance
// along the flow normal, whereas an intentional corridor stays near constant width.
inline bool smart_fill_is_sharp_enclosed_gap(
    const uint8_t* is_open, int32_t w, int32_t h,
    double mid_x, double mid_y, const NarrowCutResult& cut
) noexcept {
    if (!cut.valid) return false;
    const double W = cut.len;
    if (W <= 10.5) return true; // Narrow gaps <= 10px are always treated as genuine gaps
    const double nx = -cut.uy;
    const double ny =  cut.ux;
    const double s_max = std::clamp(0.55 * W, 10.0, 36.0);
    const double max_probe = W * 2.2 + 24.0;
    const double ray_step = (max_probe > 96.0) ? 1.5 : 1.0;

    auto cast_span_at = [&](double px, double py) noexcept -> double {
        const int32_t ix = static_cast<int32_t>(std::floor(px));
        const int32_t iy = static_cast<int32_t>(std::floor(py));
        if (ix < 0 || iy < 0 || ix >= w || iy >= h) return -1.0;
        if (is_open[static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix)] == 0u) return -1.0;
        auto one_side = [&](double sg) noexcept -> double {
            double q = 0.5;
            for (; q <= max_probe; q += ray_step) {
                const int32_t xx = static_cast<int32_t>(std::floor(px + cut.ux * q * sg));
                const int32_t yy = static_cast<int32_t>(std::floor(py + cut.uy * q * sg));
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) break;
                if (is_open[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)] == 0u) break;
            }
            return q;
        };
        return one_side(-1.0) + one_side(1.0);
    };

    auto max_flare_side = [&](double dir_sg) noexcept -> double {
        double best_span = W;
        for (double s = 2.0; s <= s_max; s += 2.0) {
            const double px = mid_x + nx * s * dir_sg;
            const double py = mid_y + ny * s * dir_sg;
            const double sp = cast_span_at(px, py);
            if (sp < 0.0) break; // hit perpendicular far wall of a tight chamber
            if (sp > best_span) best_span = sp;
            if (best_span >= W * 1.6) break;
        }
        return best_span;
    };

    const double flare_pos = max_flare_side( 1.0);
    const double flare_neg = max_flare_side(-1.0);
    const bool both_flare = (flare_pos >= W * 1.35) && (flare_neg >= W * 1.35);
    const bool asym_flare = (std::max(flare_pos, flare_neg) >= W * 1.80) &&
                            (std::min(flare_pos, flare_neg) >= W * 1.20);
    return both_flare || asym_flare;
}

// Check if straight segment between (x0,y0) and (x1,y1) crosses any real ink wall (is_open == 0)
inline bool smart_fill_has_wall_between(
    const uint8_t* is_open, int32_t w, int32_t h,
    double x0, double y0, double x1, double y1
) noexcept {
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    const double len = std::hypot(dx, dy);
    if (len < 1.5) return false;
    const int32_t steps = static_cast<int32_t>(std::ceil(len * 2.0));
    for (int32_t i = 1; i < steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int32_t ix = static_cast<int32_t>(std::floor(x0 + dx * t));
        const int32_t iy = static_cast<int32_t>(std::floor(y0 + dy * t));
        if (ix < 0 || iy < 0 || ix >= w || iy >= h) return true;
        if (is_open[static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix)] == 0u) {
            return true;
        }
    }
    return false;
}

// Legacy wrapper retained for callers passing bfsDist directly
inline NarrowCutResult smart_fill_narrow_cut(
    const uint32_t* dist, int32_t w, int32_t h, double cx, double cy
) noexcept {
    constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
    constexpr double kPi = 3.14159265358979323846;
    NarrowCutResult best{};
    best.len = 1e9;
    for (int a = 0; a < 32; ++a) {
        const double th = static_cast<double>(a) * (kPi / 32.0);
        const double ux = std::cos(th);
        const double uy = std::sin(th);
        auto run = [&](double sg, bool& hw) noexcept -> double {
            hw = false;
            double q = 0.5;
            for (; q <= 48.0; q += 0.5) {
                const int32_t xx = static_cast<int32_t>(std::floor(cx + ux * q * sg));
                const int32_t yy = static_cast<int32_t>(std::floor(cy + uy * q * sg));
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) break;
                if (dist[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)] == kUn) {
                    hw = true;
                    break;
                }
            }
            return q;
        };
        bool hw0 = false, hw1 = false;
        const double e0 = run(-1.0, hw0);
        const double e1 = run( 1.0, hw1);
        if (!hw0 && !hw1) continue;
        const double len = e0 + e1;
        if (len < best.len) {
            best = NarrowCutResult{ len, ux, uy, e0, e1, hw0, hw1, true };
        }
    }
    return best;
}

// Exact squared distance from point (px, py) to segment (ax, ay)-(bx, by), plus parameter t in [0, 1]
inline double smart_fill_point_to_seg_dist2(
    double px, double py, double ax, double ay, double bx, double by, double* out_t = nullptr
) noexcept {
    const double dx = bx - ax;
    const double dy = by - ay;
    const double l2 = dx * dx + dy * dy;
    double t = 0.0;
    if (l2 > 1e-9) {
        t = std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0, 1.0);
    }
    if (out_t) *out_t = t;
    const double qx = ax + dx * t;
    const double qy = ay + dy * t;
    return (px - qx) * (px - qx) + (py - qy) * (py - qy);
}

inline SmartFillAnalysisResult analyze_smart_fill_bottlenecks(
    const sf::fill::smart::SmartFillTrace& trace,
    int32_t bounds_x,
    int32_t bounds_y,
    const std::vector<SmartFillVirtualOp>& active_ops,
    bool find_pinches = true,
    int32_t r_core = 0, // 0 = adaptive multi-scale; >0 = explicit max radius in px
    int32_t room_min_px = 64,
    int32_t gap_hint = 0,
    int32_t seed_x = INT32_MIN,
    int32_t seed_y = INT32_MIN,
    const int8_t* lab0_ptr = nullptr,
    size_t        lab0_len = 0,
    int32_t max_gap_px = 120
) {
    SmartFillAnalysisResult out;
    const int32_t w = trace.width;
    const int32_t h = trace.height;
    if (w <= 0 || h <= 0) return out;
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (trace.bfsDist.size() < n) return out;
    // Safety cap on absurdly huge canvases (> 25M px active box)
    if (n > 25165824ULL) return out;

    constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
    const uint32_t* dist = trace.bfsDist.data();
    const bool has_h8    = (trace.h8.size() >= n);
    const bool has_wl    = (trace.waveLevel.size() >= n);
    const uint8_t* h8Ptr = has_h8 ? trace.h8.data() : nullptr;
    const uint8_t* wlPtr = has_wl ? trace.waveLevel.data() : nullptr;
    const int8_t* eff_lab0 = (lab0_ptr && lab0_len >= n)
        ? lab0_ptr
        : ((trace.deferredLab0.size() >= n) ? trace.deferredLab0.data() : nullptr);
    const int32_t ox = bounds_x + trace.originX;
    const int32_t oy = bounds_y + trace.originY;
    const int32_t eff_gap = std::max(gap_hint, trace.deferredGap);

    // Build nearOpen (radius 5) & nearDam (radius 7) masks ONLY when active_ops is non-empty!
    std::vector<uint8_t> near_open;
    std::vector<uint8_t> near_dam;
    const bool has_ops = !active_ops.empty();
    if (has_ops) {
        near_open.assign(n, 0u);
        near_dam.assign(n, 0u);
        auto stamp_mask = [&](std::vector<uint8_t>& m, int32_t lx, int32_t ly, int32_t rad) {
            const int32_t y0 = std::max(0, ly - rad);
            const int32_t y1 = std::min(h - 1, ly + rad);
            const int32_t x0 = std::max(0, lx - rad);
            const int32_t x1 = std::min(w - 1, lx + rad);
            if (x0 > x1 || y0 > y1) return;
            for (int32_t yy = y0; yy <= y1; ++yy) {
                std::memset(m.data() + static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(x0),
                            1, static_cast<size_t>(x1 - x0 + 1));
            }
        };
        for (const auto& op : active_ops) {
            const int32_t rad = (op.kind == SmartFillOpKind::Open) ? 5 : 7;
            auto& target_mask = (op.kind == SmartFillOpKind::Open) ? near_open : near_dam;
            for (const auto& c : op.cells) {
                const int32_t lx = c.x - ox;
                const int32_t ly = c.y - oy;
                if (lx < -rad || ly < -rad || lx >= w + rad || ly >= h + rad) continue;
                stamp_mask(target_mask, lx, ly, rad);
            }
        }
    }

    // 1. Build open-interior mask (`is_open`) + exact O(N) 2-pass (2,3) Chamfer clearance transform!
    //    CRITICAL FIX: `orderedFlood` writes `waveLevel[ni] = parent_bucket_level` (NOT `h8[ni]`), so even
    //    a solid anti-aliased or pale stroke (h8 = 54..254) adjacent to an AA fringe gets `waveLevel = 1..36`!
    //    Using exact Stage-2 `lab0 == 1` (with strict `wl == 0 && h8 == 0` fallback when `lab0` is absent)
    //    guarantees:
    //      - 100% of solid strokes of ANY opacity/AA (including pale sketch/pencil lines) stay solid walls;
    //      - gaps already closed by Close Gap (`lab0 == 0`) are never falsely flagged;
    //      - 100% of real leak channels (`lab0 == 1`, including soft-brush valleys) remain open!
    const int32_t eff_max_gap = std::clamp(max_gap_px > 0 ? max_gap_px : 120, 16, 512);
    const int32_t kMaxChamferCap = (r_core > 0)
        ? std::clamp(r_core * 2 + 2, 4, 524)
        : std::clamp(std::max(eff_max_gap + 12, eff_gap * 2 + 28), 32, 524);
    const uint16_t cap16 = static_cast<uint16_t>(kMaxChamferCap);

    std::vector<uint8_t>  is_open(n, 0u);
    std::vector<uint16_t> clear_d(n, 0u);
    uint64_t filled_cnt = 0ULL;
    uint64_t open_cnt   = 0ULL;
    bool any_open_border = false;
    int32_t seed_idx = -1;
    if (seed_x != INT32_MIN && seed_y != INT32_MIN) {
        const int32_t lsx = seed_x - ox;
        const int32_t lsy = seed_y - oy;
        if (lsx >= 0 && lsx < w && lsy >= 0 && lsy < h) {
            seed_idx = lsy * w + lsx;
        }
    }

    {
        uint8_t*  openPtr = is_open.data();
        uint16_t* cdPtr   = clear_d.data();
        for (int32_t y = 0; y < h; ++y) {
            const size_t ro = static_cast<size_t>(y) * static_cast<size_t>(w);
            const uint32_t* dRow = dist + ro;
            const uint8_t*  wRow = wlPtr ? (wlPtr + ro) : nullptr;
            const uint8_t*  hRow = h8Ptr ? (h8Ptr + ro) : nullptr;
            const int8_t*   lRow = eff_lab0 ? (eff_lab0 + ro) : nullptr;
            uint8_t*  oRow = openPtr + ro;
            uint16_t* cRow = cdPtr + ro;
            const bool y_edge = (y == 0 || y == h - 1);
            for (int32_t x = 0; x < w; ++x) {
                const uint32_t dv = dRow[x];
                if (dv == kUn) continue;
                ++filled_cnt;
                if (dv == 0u && seed_idx < 0) {
                    seed_idx = static_cast<int32_t>(ro) + x;
                }
                const bool open_px = lRow
                    ? (lRow[x] == 1)
                    : ((!wRow || wRow[x] == 0u) && (!hRow || hRow[x] == 0u));
                if (open_px) {
                    oRow[x] = 1u;
                    cRow[x] = cap16;
                    ++open_cnt;
                    if (y_edge || x == 0 || x == w - 1) any_open_border = true;
                }
            }
        }
    }
    out.filled_pixels = filled_cnt;
    out.border_leaked = any_open_border;
    if (filled_cnt < static_cast<uint64_t>(room_min_px) || open_cnt < 16ULL) return out;

    // 1b. Pre-DT Invisible Dust & Floating Interior Speck Sanitizer + Small Interior Island Classifier:
    //     - Invisible faint smudges/eraser dust (`max_h8 <= 24`, completely filled over by orderedFlood,
    //       not connected to any real stroke or image border) MUST NOT act as solid walls — otherwise a
    //       single invisible alpha=2 speck in the middle of an enclosed arm cuts clear_d in half and
    //       spawns two bogus red gap rings straddling solid green paint!
    //     - Tiny isolated floating interior dots (<= 8x8, area <= 36) inside enclosed fills (!any_open_border)
    //       are also sanitized before DT, and medium isolated interior islands (< 16x16, area <= 144, e.g.
    //       freckles/buttons/pupils) are tagged `wall_class == 3` so enclosed gap detection never places
    //       fake dams jumping from a floating freckle to an outer contour!
    std::vector<uint8_t> wall_class(n, 0u); // 0=unvisited, 1=real wall, 2=sanitized speck, 3=small interior island
    {
        uint8_t*  openPtr = is_open.data();
        uint16_t* cdPtr   = clear_d.data();
        uint8_t*  wcPtr   = wall_class.data();
        std::vector<int32_t> comp;
        comp.reserve(280);
        for (int32_t y = 0; y < h; ++y) {
            const size_t ro = static_cast<size_t>(y) * static_cast<size_t>(w);
            for (int32_t x = 0; x < w; ++x) {
                const size_t idx = ro + static_cast<size_t>(x);
                if (openPtr[idx] != 0u || wcPtr[idx] != 0u) continue;
                // Only inspect wall pixels adjacent to open interior (O(boundary) total work!)
                const bool adj_open =
                    (x > 0 && openPtr[idx - 1] != 0u) ||
                    (x + 1 < w && openPtr[idx + 1] != 0u) ||
                    (y > 0 && openPtr[idx - static_cast<size_t>(w)] != 0u) ||
                    (y + 1 < h && openPtr[idx + static_cast<size_t>(w)] != 0u);
                if (!adj_open) continue;

                comp.clear();
                comp.push_back(static_cast<int32_t>(idx));
                wcPtr[idx] = 4u; // in-progress marker
                size_t qh = 0u;
                bool is_real_wall = false;
                bool all_filled = (dist[idx] != kUn);
                uint8_t max_h8 = has_h8 ? h8Ptr[idx] : 255u;
                int32_t min_x = x, max_x = x, min_y = y, max_y = y;

                while (qh < comp.size() && !is_real_wall) {
                    const int32_t p = comp[qh++];
                    const int32_t px = p % w;
                    const int32_t py = p / w;
                    if (px == 0 || px == w - 1 || py == 0 || py == h - 1) {
                        is_real_wall = true;
                        break;
                    }
                    if (px < min_x) min_x = px;
                    if (px > max_x) max_x = px;
                    if (py < min_y) min_y = py;
                    if (py > max_y) max_y = py;
                    const int32_t c_bw = max_x - min_x + 1;
                    const int32_t c_bh = max_y - min_y + 1;
                    if (comp.size() > 256u || (max_h8 > 24u && (comp.size() > 144u || c_bw >= 16 || c_bh >= 16))) {
                        is_real_wall = true;
                        break;
                    }
                    for (int32_t dy = -1; dy <= 1 && !is_real_wall; ++dy) {
                        const int32_t ny = py + dy;
                        const size_t nro = static_cast<size_t>(ny) * static_cast<size_t>(w);
                        for (int32_t dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int32_t nx = px + dx;
                            const size_t np = nro + static_cast<size_t>(nx);
                            if (openPtr[np] != 0u) continue;
                            const uint8_t wc = wcPtr[np];
                            if (wc == 1u) {
                                is_real_wall = true;
                                break;
                            }
                            if (wc == 0u) {
                                wcPtr[np] = 4u;
                                comp.push_back(static_cast<int32_t>(np));
                                if (dist[np] == kUn) all_filled = false;
                                if (has_h8 && h8Ptr[np] > max_h8) max_h8 = h8Ptr[np];
                            }
                        }
                    }
                }

                if (is_real_wall) {
                    for (int32_t p : comp) wcPtr[static_cast<size_t>(p)] = 1u;
                } else {
                    const int32_t c_bw = max_x - min_x + 1;
                    const int32_t c_bh = max_y - min_y + 1;
                    const bool is_faint_dust = has_h8 && (max_h8 <= 24u) && all_filled;
                    const bool is_tiny_enclosed_dot = !any_open_border && (comp.size() <= 36u) && (c_bw <= 8) && (c_bh <= 8);
                    if (is_faint_dust || is_tiny_enclosed_dot) {
                        for (int32_t p : comp) {
                            const size_t up = static_cast<size_t>(p);
                            wcPtr[up]   = 2u;
                            openPtr[up] = 1u;
                            cdPtr[up]   = cap16;
                        }
                        open_cnt += static_cast<uint64_t>(comp.size());
                        ++out.specks_sanitized;
                    } else {
                        for (int32_t p : comp) wcPtr[static_cast<size_t>(p)] = 3u;
                    }
                }
            }
        }
    }

    auto cut_hits_small_interior_island = [&](double mx, double my, const NarrowCutResult& c) noexcept -> bool {
        if (!c.valid) return false;
        const uint8_t* wcPtr = wall_class.data();
        const uint8_t* opPtr = is_open.data();
        auto end_is_island = [&](double ex, double ey) noexcept -> bool {
            const int32_t cx = std::clamp(static_cast<int32_t>(std::floor(ex)), 0, w - 1);
            const int32_t cy = std::clamp(static_cast<int32_t>(std::floor(ey)), 0, h - 1);
            const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(w) + static_cast<size_t>(cx);
            if (opPtr[ci] == 0u) return wcPtr[ci] == 3u;
            for (int32_t dy = -1; dy <= 1; ++dy) {
                const int32_t ny = cy + dy;
                if (ny < 0 || ny >= h) continue;
                for (int32_t dx = -1; dx <= 1; ++dx) {
                    const int32_t nx = cx + dx;
                    if (nx < 0 || nx >= w) continue;
                    const size_t ni = static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx);
                    if (opPtr[ni] == 0u) return wcPtr[ni] == 3u;
                }
            }
            return false;
        };
        const double x0 = mx - c.ux * (c.e0 + 0.5);
        const double y0 = my - c.uy * (c.e0 + 0.5);
        const double x1 = mx + c.ux * (c.e1 + 0.5);
        const double y1 = my + c.uy * (c.e1 + 0.5);
        return (c.hit_wall_0 && end_is_island(x0, y0)) || (c.hit_wall_1 && end_is_island(x1, y1));
    };

    // 2-pass (2,3) Chamfer distance transform: cardinal step = +2, diagonal step = +3
    // -> `clear_d[p]` approximates Euclidean diameter (`2 * radius`) within 6% at all angles up to 512 px!
    // Image borders are treated as open (`cap16`), never fake walls.
    {
        uint16_t* cd = clear_d.data();
        // Forward pass (top-left -> bottom-right)
        for (int32_t y = 0; y < h; ++y) {
            uint16_t* row = cd + static_cast<size_t>(y) * static_cast<size_t>(w);
            const uint16_t* prev = (y > 0) ? (row - w) : nullptr;
            for (int32_t x = 0; x < w; ++x) {
                uint16_t v = row[x];
                if (v == 0u) continue;
                if (x > 0) {
                    const uint16_t c = static_cast<uint16_t>(std::min<int32_t>(cap16, row[x - 1] + 2));
                    if (c < v) v = c;
                }
                if (prev) {
                    const uint16_t cu = static_cast<uint16_t>(std::min<int32_t>(cap16, prev[x] + 2));
                    if (cu < v) v = cu;
                    if (x > 0) {
                        const uint16_t cul = static_cast<uint16_t>(std::min<int32_t>(cap16, prev[x - 1] + 3));
                        if (cul < v) v = cul;
                    }
                    if (x + 1 < w) {
                        const uint16_t cur = static_cast<uint16_t>(std::min<int32_t>(cap16, prev[x + 1] + 3));
                        if (cur < v) v = cur;
                    }
                }
                row[x] = v;
            }
        }
        // Backward pass (bottom-right -> top-left)
        for (int32_t y = h - 1; y >= 0; --y) {
            uint16_t* row = cd + static_cast<size_t>(y) * static_cast<size_t>(w);
            const uint16_t* next = (y + 1 < h) ? (row + w) : nullptr;
            for (int32_t x = w - 1; x >= 0; --x) {
                uint16_t v = row[x];
                if (v == 0u) continue;
                if (x + 1 < w) {
                    const uint16_t c = static_cast<uint16_t>(std::min<int32_t>(cap16, row[x + 1] + 2));
                    if (c < v) v = c;
                }
                if (next) {
                    const uint16_t cdwn = static_cast<uint16_t>(std::min<int32_t>(cap16, next[x] + 2));
                    if (cdwn < v) v = cdwn;
                    if (x + 1 < w) {
                        const uint16_t cdr = static_cast<uint16_t>(std::min<int32_t>(cap16, next[x + 1] + 3));
                        if (cdr < v) v = cdr;
                    }
                    if (x > 0) {
                        const uint16_t cdl = static_cast<uint16_t>(std::min<int32_t>(cap16, next[x - 1] + 3));
                        if (cdl < v) v = cdl;
                    }
                }
                row[x] = v;
            }
        }
    }

    // Collect 1px open boundary pixels (`clear_d == 2 || clear_d == 3`) for blocked-pinch detector
    std::vector<int32_t> bnd_pixels;
    if (find_pinches && has_h8 && n <= 4194304ULL) {
        bnd_pixels.reserve(std::min<size_t>(n, 16384u));
        const uint16_t* cd = clear_d.data();
        for (size_t i = 0; i < n; ++i) {
            if (cd[i] == 2u || cd[i] == 3u) {
                bnd_pixels.push_back(static_cast<int32_t>(i));
            }
        }
    }

    // Snap seed_idx to nearest open pixel if click landed on an AA fringe or unrecorded pixel
    if (seed_idx < 0 || is_open[static_cast<size_t>(seed_idx)] == 0u) {
        const int32_t sx0 = (seed_idx >= 0) ? (seed_idx % w) : (w / 2);
        const int32_t sy0 = (seed_idx >= 0) ? (seed_idx / w) : (h / 2);
        int32_t best_d2 = 0x7FFFFFFF;
        int32_t found_s = -1;
        for (int32_t dy = -16; dy <= 16; ++dy) {
            const int32_t yy = sy0 + dy;
            if (yy < 0 || yy >= h) continue;
            for (int32_t dx = -16; dx <= 16; ++dx) {
                const int32_t xx = sx0 + dx;
                if (xx < 0 || xx >= w) continue;
                const int32_t idx = yy * w + xx;
                if (is_open[static_cast<size_t>(idx)] != 0u) {
                    const int32_t d2 = dx * dx + dy * dy;
                    if (d2 < best_d2) { best_d2 = d2; found_s = idx; }
                }
            }
        }
        if (found_s >= 0) {
            seed_idx = found_s;
        } else {
            uint32_t min_d = kUn;
            for (size_t i = 0; i < n; ++i) {
                if (is_open[i] != 0u && dist[i] < min_d) {
                    min_d = dist[i];
                    seed_idx = static_cast<int32_t>(i);
                }
            }
        }
    }

    struct SpanItem {
        int32_t y;
        int32_t x0;
        int32_t x1;
        int32_t py;
        int32_t plx;
        int32_t prx;
    };
    std::vector<SpanItem> span_stack;
    span_stack.reserve(4096);

    // 2. Seed-anchored multi-scale room decomposition & parallel-gap peeling!
    if (seed_idx >= 0) {
        const uint16_t* cdPtr = clear_d.data();

        // Monotone plateau-aware steepest ascent on `clear_d` from `seed_idx`.
        // Fast greedy uphill first; if stuck on a flat Chamfer (2,3) plateau (e.g. narrow
        // spout, corridor, or acute triangle apex), runs a bounded non-decreasing plateau BFS
        // (`cd >= cur_v`, then `cd >= cur_v - 1` for oblique Chamfer ripples) so it climbs into
        // the true chamber core without ever crossing a narrower bottleneck gap!
        std::vector<uint32_t> climb_mark;
        uint32_t climb_gen = 0u;
        std::vector<int32_t> climb_q;
        auto climb_seed_to_thresh = [&](int32_t start_p, uint16_t thresh) -> int32_t {
            int32_t cur = start_p;
            for (int outer = 0; outer < 128; ++outer) {
                // Fast O(1)-per-step strict uphill climb
                for (int step = 0; step < 1024; ++step) {
                    if (cdPtr[cur] > thresh) return cur;
                    const int32_t cx = cur % w;
                    const int32_t cy = cur / w;
                    int32_t best_p = -1;
                    uint16_t best_v = cdPtr[cur];
                    for (int32_t dy = -1; dy <= 1; ++dy) {
                        const int32_t ny = cy + dy;
                        if (ny < 0 || ny >= h) continue;
                        const int32_t nro = ny * w;
                        for (int32_t dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int32_t nx = cx + dx;
                            if (nx < 0 || nx >= w) continue;
                            const int32_t np = nro + nx;
                            if (cdPtr[np] > best_v) {
                                best_v = cdPtr[np];
                                best_p = np;
                            }
                        }
                    }
                    if (best_p < 0) break;
                    cur = best_p;
                }
                if (cdPtr[cur] > thresh) return cur;

                // Plateau escape: BFS across pixels with cd >= floor_v to reach any pixel > cur_v
                const uint16_t cur_v = cdPtr[cur];
                if (cur_v == 0u) return -1;
                if (climb_mark.empty()) climb_mark.assign(n, 0u);
                int32_t higher_p = -1;
                for (int pass = 0; pass < 2 && higher_p < 0; ++pass) {
                    if (pass == 1 && cur_v < 4u) break;
                    const uint16_t floor_v = (pass == 0) ? cur_v : static_cast<uint16_t>(cur_v - 1u);
                    if (++climb_gen == 0u) {
                        std::fill(climb_mark.begin(), climb_mark.end(), 0u);
                        climb_gen = 1u;
                    }
                    climb_q.clear();
                    climb_q.push_back(cur);
                    climb_mark[static_cast<size_t>(cur)] = climb_gen;
                    size_t qh = 0u;
                    constexpr size_t kMaxPlateauVisit = 65536u;
                    while (qh < climb_q.size() && climb_q.size() < kMaxPlateauVisit && higher_p < 0) {
                        const int32_t p = climb_q[qh++];
                        const int32_t px = p % w;
                        const int32_t py = p / w;
                        for (int32_t dy = -1; dy <= 1 && higher_p < 0; ++dy) {
                            const int32_t ny = py + dy;
                            if (ny < 0 || ny >= h) continue;
                            const int32_t nro = ny * w;
                            for (int32_t dx = -1; dx <= 1; ++dx) {
                                if (dx == 0 && dy == 0) continue;
                                const int32_t nx = px + dx;
                                if (nx < 0 || nx >= w) continue;
                                const int32_t np = nro + nx;
                                const uint16_t nv = cdPtr[np];
                                if (nv > cur_v) {
                                    higher_p = np;
                                    break;
                                }
                                if (nv >= floor_v && climb_mark[static_cast<size_t>(np)] != climb_gen) {
                                    climb_mark[static_cast<size_t>(np)] = climb_gen;
                                    climb_q.push_back(np);
                                }
                            }
                        }
                    }
                }
                if (higher_p < 0) break;
                cur = higher_p;
            }
            return (cdPtr[cur] > thresh) ? cur : -1;
        };

        struct ScaleEval {
            uint16_t thresh = 0u;
            int32_t  seed_core_p = -1;
            int32_t  seed_area = 0;
            bool     seed_border = false;
            uint8_t  seed_edge_mask = 0u; // bit0=L, bit1=R, bit2=T, bit3=B
            int32_t  other_qual = 0;
            int32_t  max_other_area = 0;
            int16_t  best_other_in_prev_id = -1;
            bool     any_other_in_prev_seed = false;
            int32_t  max_other_in_prev_seed_area = 0;
            bool     any_other_in_prev_seed_border = false;
            bool     any_other_border_larger = false;
            int32_t  seed_x0 = 0, seed_y0 = 0, seed_x1 = 0, seed_y1 = 0;
        };

        std::vector<int16_t> room(n, int16_t{-1});
        std::vector<int32_t> room_area;
        std::vector<uint8_t> room_border;
        std::vector<uint8_t> room_edge_mask;
        std::vector<int32_t> room_seed_px;
        std::vector<int32_t> room_bx0;
        std::vector<int32_t> room_by0;
        std::vector<int32_t> room_bx1;
        std::vector<int32_t> room_by1;

        auto flood_rooms_at = [&](uint16_t thresh, int32_t seed_p,
                                  int32_t min_seed_area,
                                  bool seed_only,
                                  const std::vector<uint8_t>* prev_seed_mask,
                                  int32_t scan_x0 = 0, int32_t scan_y0 = 0,
                                  int32_t scan_x1 = -1, int32_t scan_y1 = -1,
                                  bool restrict_to_prev = false) -> ScaleEval {
            ScaleEval ev{};
            ev.thresh = thresh;
            ev.seed_core_p = seed_p;
            if (seed_p < 0) return ev;

            if (scan_x1 < 0) scan_x1 = w;
            if (scan_y1 < 0) scan_y1 = h;
            scan_x0 = std::clamp(scan_x0, 0, w);
            scan_y0 = std::clamp(scan_y0, 0, h);
            scan_x1 = std::clamp(scan_x1, scan_x0, w);
            scan_y1 = std::clamp(scan_y1, scan_y0, h);

            if (restrict_to_prev && prev_seed_mask != nullptr) {
                for (int32_t y = scan_y0; y < scan_y1; ++y) {
                    std::memset(room.data() + static_cast<size_t>(y) * static_cast<size_t>(w) + scan_x0,
                                0xFF, static_cast<size_t>(scan_x1 - scan_x0) * sizeof(int16_t));
                }
            } else {
                std::memset(room.data(), 0xFF, n * sizeof(int16_t));
            }
            room_area.clear();
            room_border.clear();
            room_edge_mask.clear();
            room_seed_px.clear();
            room_bx0.clear();
            room_by0.clear();
            room_bx1.clear();
            room_by1.clear();
            int16_t* rmPtr = room.data();
            const uint8_t* psmPtr = (restrict_to_prev && prev_seed_mask != nullptr) ? prev_seed_mask->data() : nullptr;

            auto flood_one = [&](int32_t sx, int32_t sy, int32_t* out_x0, int32_t* out_y0,
                                 int32_t* out_x1, int32_t* out_y1) -> int16_t {
                if (room_area.size() >= 32000u) return int16_t{-1};
                const int16_t id = static_cast<int16_t>(room_area.size());
                int32_t area = 0;
                uint8_t bdr = 0u;
                uint8_t emask = 0u;
                int32_t bx0 = w, by0 = h, bx1 = 0, by1 = 0;
                span_stack.clear();
                span_stack.push_back(SpanItem{sy, sx, sx, -1, 0, -1});
                while (!span_stack.empty()) {
                    const SpanItem sp = span_stack.back();
                    span_stack.pop_back();
                    const size_t ro = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                    const uint16_t* cRow = cdPtr + ro;
                    int16_t* rRow = rmPtr + ro;
                    const uint8_t* mRow = psmPtr ? (psmPtr + ro) : nullptr;
                    if (sp.y == 0)     { bdr = 1u; emask |= 4u; }
                    if (sp.y == h - 1) { bdr = 1u; emask |= 8u; }
                    int32_t x = sp.x0;
                    while (x <= sp.x1) {
                        if (cRow[x] <= thresh || rRow[x] >= 0 || (mRow && mRow[x] == 0u)) { ++x; continue; }
                        int32_t lx = x;
                        while (lx > 0 && cRow[lx - 1] > thresh && rRow[lx - 1] < 0 && (!mRow || mRow[lx - 1] != 0u)) --lx;
                        int32_t rx = x;
                        while (rx + 1 < w && cRow[rx + 1] > thresh && rRow[rx + 1] < 0 && (!mRow || mRow[rx + 1] != 0u)) ++rx;
                        if (lx == 0)     { bdr = 1u; emask |= 1u; }
                        if (rx == w - 1) { bdr = 1u; emask |= 2u; }
                        if (lx < bx0) bx0 = lx;
                        if (rx + 1 > bx1) bx1 = rx + 1;
                        if (sp.y < by0) by0 = sp.y;
                        if (sp.y + 1 > by1) by1 = sp.y + 1;
                        for (int32_t cx = lx; cx <= rx; ++cx) rRow[cx] = id;
                        area += (rx - lx + 1);
                        auto pushR = [&](int32_t ny) {
                            if (ny < 0 || ny >= h) return;
                            if (ny != sp.py || sp.prx < sp.plx) {
                                span_stack.push_back(SpanItem{ny, lx, rx, sp.y, lx, rx});
                            } else {
                                if (lx < sp.plx) span_stack.push_back(SpanItem{ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx});
                                if (rx > sp.prx) span_stack.push_back(SpanItem{ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx});
                            }
                        };
                        pushR(sp.y - 1);
                        pushR(sp.y + 1);
                        x = rx + 1;
                    }
                }
                room_area.push_back(area);
                room_border.push_back(bdr);
                room_edge_mask.push_back(emask);
                room_seed_px.push_back(sy * w + sx);
                room_bx0.push_back(bx0);
                room_by0.push_back(by0);
                room_bx1.push_back(bx1);
                room_by1.push_back(by1);
                if (out_x0) *out_x0 = bx0;
                if (out_y0) *out_y0 = by0;
                if (out_x1) *out_x1 = bx1;
                if (out_y1) *out_y1 = by1;
                return id;
            };

            // Room 0 is ALWAYS the seed's room!
            const int16_t sid = flood_one(seed_p % w, seed_p / w, &ev.seed_x0, &ev.seed_y0, &ev.seed_x1, &ev.seed_y1);
            if (sid != 0) return ev;
            ev.seed_area      = room_area[0];
            ev.seed_border    = (room_border[0] != 0u);
            ev.seed_edge_mask = room_edge_mask[0];
            if (ev.seed_area < min_seed_area || seed_only) return ev;

            // Flood remaining rooms at `thresh` (AVX2 fast-skip over <= thresh runs)
            for (int32_t y0 = scan_y0; y0 < scan_y1; ++y0) {
                const size_t ro = static_cast<size_t>(y0) * static_cast<size_t>(w);
                const uint16_t* cRow = cdPtr + ro;
                int16_t* rRow = rmPtr + ro;
                const uint8_t* mRow = psmPtr ? (psmPtr + ro) : nullptr;
                int32_t x0 = scan_x0;
#if defined(__AVX2__)
                // clear_d <= 524 < 32767 so signed _mm256_cmpgt_epi16 is exact!
                const __m256i vTh = _mm256_set1_epi16(static_cast<int16_t>(thresh));
                for (; x0 + 16 <= scan_x1; x0 += 16) {
                    const __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cRow + x0));
                    uint32_t m = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpgt_epi16(vc, vTh)));
                    while (m != 0u) {
                        const int32_t bit = static_cast<int32_t>(std::countr_zero(m)) >> 1;
                        const int32_t cx = x0 + bit;
                        if (rRow[cx] < 0 && (!mRow || mRow[cx] != 0u)) {
                            const bool in_prev = (prev_seed_mask != nullptr) &&
                                                 ((*prev_seed_mask)[ro + static_cast<size_t>(cx)] != 0u);
                            const int16_t id = flood_one(cx, y0, nullptr, nullptr, nullptr, nullptr);
                            if (id > 0 && room_area[static_cast<size_t>(id)] >= room_min_px) {
                                ++ev.other_qual;
                                const int32_t ra = room_area[static_cast<size_t>(id)];
                                if (ra > ev.max_other_area) ev.max_other_area = ra;
                                if (room_border[static_cast<size_t>(id)] != 0u && ra > ev.seed_area) {
                                    ev.any_other_border_larger = true;
                                }
                                if (in_prev) {
                                    ev.any_other_in_prev_seed = true;
                                    if (ra > ev.max_other_in_prev_seed_area) {
                                        ev.max_other_in_prev_seed_area = ra;
                                        ev.best_other_in_prev_id = id;
                                    }
                                    if (room_border[static_cast<size_t>(id)] != 0u) ev.any_other_in_prev_seed_border = true;
                                }
                            }
                        }
                        m &= ~(3u << (bit * 2));
                    }
                }
#endif
                for (; x0 < scan_x1; ++x0) {
                    if (cRow[x0] > thresh && rRow[x0] < 0 && (!mRow || mRow[x0] != 0u)) {
                        const bool in_prev = (prev_seed_mask != nullptr) &&
                                             ((*prev_seed_mask)[ro + static_cast<size_t>(x0)] != 0u);
                        const int16_t id = flood_one(x0, y0, nullptr, nullptr, nullptr, nullptr);
                        if (id > 0 && room_area[static_cast<size_t>(id)] >= room_min_px) {
                            ++ev.other_qual;
                            const int32_t ra = room_area[static_cast<size_t>(id)];
                            if (ra > ev.max_other_area) ev.max_other_area = ra;
                            if (room_border[static_cast<size_t>(id)] != 0u && ra > ev.seed_area) {
                                ev.any_other_border_larger = true;
                            }
                            if (in_prev) {
                                ev.any_other_in_prev_seed = true;
                                if (ra > ev.max_other_in_prev_seed_area) {
                                    ev.max_other_in_prev_seed_area = ra;
                                    ev.best_other_in_prev_id = id;
                                }
                                if (room_border[static_cast<size_t>(id)] != 0u) ev.any_other_in_prev_seed_border = true;
                            }
                        }
                    }
                }
            }
            return ev;
        };

        // Quick single-path sharp-gap verifier between room 0 and a target split room at threshold `T`
        // (runs inside the tight bounding box of the parent region -> < 0.3 ms!).
        std::vector<uint16_t> probe_cap;
        std::vector<int32_t>  probe_par;
        std::vector<int32_t>  probe_touched;
        auto split_is_sharp_gap = [&](uint16_t T, int16_t target_room,
                                      int32_t bx0, int32_t by0, int32_t bx1, int32_t by1) -> bool {
            if (T <= 10u) return true;
            if (probe_cap.empty()) {
                probe_cap.assign(n, 0u);
                probe_par.assign(n, -1);
            }
            for (int32_t t : probe_touched) {
                probe_cap[static_cast<size_t>(t)] = 0u;
                probe_par[static_cast<size_t>(t)] = -1;
            }
            probe_touched.clear();
            const int32_t max_b = static_cast<int32_t>(cap16);
            std::vector<std::vector<int32_t>> pb(static_cast<size_t>(max_b) + 1u);

            const int32_t rx0 = std::max(0, bx0 - 2);
            const int32_t ry0 = std::max(0, by0 - 2);
            const int32_t rx1 = std::min(w, bx1 + 2);
            const int32_t ry1 = std::min(h, by1 + 2);
            for (int32_t y = ry0; y < ry1; ++y) {
                const size_t ro = static_cast<size_t>(y) * static_cast<size_t>(w);
                for (int32_t x = rx0; x < rx1; ++x) {
                    const size_t p = ro + static_cast<size_t>(x);
                    if (room[p] == 0) {
                        const int32_t pi = static_cast<int32_t>(p);
                        probe_cap[p] = cap16;
                        probe_touched.push_back(pi);
                        if ((x > 0 && room[p - 1] != 0) || (x + 1 < w && room[p + 1] != 0) ||
                            (y > 0 && room[p - w] != 0) || (y + 1 < h && room[p + w] != 0)) {
                            pb[static_cast<size_t>(max_b)].push_back(pi);
                        }
                    }
                }
            }

            int32_t found = -1;
            int32_t lo = 0;
            for (int32_t cap = max_b; cap >= 1 && found < 0; --cap) {
                auto& b = pb[static_cast<size_t>(cap)];
                size_t head = 0u;
                while (head < b.size()) {
                    const int32_t a = b[head++];
                    if (probe_cap[static_cast<size_t>(a)] != static_cast<uint16_t>(cap)) continue;
                    const int32_t x = a % w;
                    const int32_t y = a / w;
                    const int32_t nbs[4] = {
                        (x > 0)     ? (a - 1) : -1,
                        (x < w - 1) ? (a + 1) : -1,
                        (y > 0)     ? (a - w) : -1,
                        (y < h - 1) ? (a + w) : -1
                    };
                    for (int32_t j : nbs) {
                        if (j < 0 || cdPtr[j] == 0u) continue;
                        const uint16_t nc = std::min<uint16_t>(cdPtr[j], static_cast<uint16_t>(cap));
                        if (nc > probe_cap[static_cast<size_t>(j)]) {
                            if (probe_cap[static_cast<size_t>(j)] == 0u) probe_touched.push_back(j);
                            probe_cap[static_cast<size_t>(j)] = nc;
                            probe_par[static_cast<size_t>(j)] = a;
                            const int16_t rj = room[static_cast<size_t>(j)];
                            if (rj > 0 && (target_room < 0 || rj == target_room) &&
                                room_area[static_cast<size_t>(rj)] >= room_min_px) {
                                found = j;
                                lo = nc;
                                break;
                            }
                            pb[static_cast<size_t>(nc)].push_back(j);
                        }
                    }
                    if (found >= 0) break;
                }
            }
            if (found < 0 || lo <= 0 || lo > static_cast<int32_t>(T)) return false;

            std::vector<int32_t> path;
            for (int32_t j = found; j >= 0 && path.size() < 200000u; j = probe_par[static_cast<size_t>(j)]) {
                path.push_back(j);
                if (room[static_cast<size_t>(j)] == 0) break;
            }
            if (path.size() < 2u || room[static_cast<size_t>(path.back())] != 0) return false;

            std::vector<size_t> tie;
            for (size_t q = 0; q < path.size(); ++q) {
                const int32_t p = path[q];
                if (room[static_cast<size_t>(p)] != 0 && cdPtr[p] <= static_cast<uint16_t>(lo + 1)) {
                    tie.push_back(q);
                }
            }
            if (tie.empty()) return false;
            const size_t bi = tie[tie.size() >> 1];
            const int32_t bp = path[bi];
            const size_t sk = static_cast<size_t>(std::clamp(lo / 3 + 2, 3, 24));
            const int32_t pa = path[std::min(bi + sk, path.size() - 1u)];
            const int32_t pb_pt = path[(bi >= sk) ? (bi - sk) : 0u];
            const double fx = static_cast<double>((pb_pt % w) - (pa % w));
            const double fy = static_cast<double>((pb_pt / w) - (pa / w));
            const double mr = std::max(24.0, static_cast<double>(lo) * 1.6 + 16.0);
            const auto nc = smart_fill_narrow_cut_open(
                is_open.data(), w, h,
                static_cast<double>(bp % w) + 0.5, static_cast<double>(bp / w) + 0.5,
                mr, fx, fy, true, (mr > 64.0) ? 1.0 : 0.5
            );
            if (!nc.valid) return false;
            const double mx = static_cast<double>(bp % w) + 0.5 + 0.5 * nc.ux * (nc.e1 - nc.e0);
            const double my = static_cast<double>(bp / w) + 0.5 + 0.5 * nc.uy * (nc.e1 - nc.e0);
            if (!any_open_border && cut_hits_small_interior_island(mx, my, nc)) return false;
            return smart_fill_is_sharp_enclosed_gap(is_open.data(), w, h, mx, my, nc);
        };

        // Build candidate threshold ladder (Chamfer units ~= gap width in px, up to `eff_max_gap`)
        std::vector<uint16_t> ladder;
        if (r_core > 0) {
            const uint16_t t_fixed = static_cast<uint16_t>(std::clamp(r_core * 2, 2, static_cast<int32_t>(cap16) - 1));
            ladder.push_back(t_fixed);
        } else {
            const int32_t t_min_start = (!has_ops && eff_gap >= 10) ? std::max<int32_t>(8, eff_gap) : 8;
            const int32_t t_max_allowed = std::min<int32_t>(
                static_cast<int32_t>(cap16) - 2, eff_max_gap);
            const int32_t raw_scales[] = { 8, 12, 16, 22, 28, 36, 48, 64, 84, 110, 144, 188, 244, 316, 408, 512 };
            for (int32_t s : raw_scales) {
                if (s >= t_min_start && s <= t_max_allowed) ladder.push_back(static_cast<uint16_t>(s));
            }
            if (ladder.empty() || ladder.back() < static_cast<uint16_t>(t_max_allowed)) {
                if (t_max_allowed >= 6) ladder.push_back(static_cast<uint16_t>(t_max_allowed));
            }
        }

        // Select the exact scale `best_ev` that isolates the clicked chamber from leaked exterior/rooms
        ScaleEval best_ev{};
        std::vector<uint8_t> best_seed_mask;
        bool have_best = false;
        int32_t active_min_seed = room_min_px;

        for (size_t li = 0; li < ladder.size(); ++li) {
            const uint16_t T = ladder[li];
            const int32_t sp = climb_seed_to_thresh(seed_idx, T);
            if (sp < 0) {
                // Tiny pocket fallback when even the smallest scale eroded away a tiny leaking eye!
                if (!have_best && r_core == 0 && any_open_border && T <= 12u) {
                    const uint16_t tiny_scales[] = { 4u, 6u };
                    for (uint16_t t_small : tiny_scales) {
                        if (t_small >= T) continue;
                        const int32_t sp_s = climb_seed_to_thresh(seed_idx, t_small);
                        if (sp_s < 0) continue;
                        const ScaleEval ev_s = flood_rooms_at(t_small, sp_s, 10, false, nullptr);
                        if (ev_s.seed_area >= 10 && ev_s.other_qual >= 1 && !ev_s.seed_border) {
                            best_ev = ev_s;
                            have_best = true;
                            active_min_seed = std::min(ev_s.seed_area, 16);
                            break;
                        }
                    }
                }
                break;
            }
            const bool post_detach = have_best && !best_ev.seed_border && !best_seed_mask.empty();
            const int32_t min_req = (!have_best && any_open_border && T <= 24u) ? 10 : room_min_px;
            const ScaleEval ev = post_detach
                ? flood_rooms_at(T, sp, room_min_px, false, &best_seed_mask,
                                 best_ev.seed_x0, best_ev.seed_y0, best_ev.seed_x1, best_ev.seed_y1, true)
                : flood_rooms_at(T, sp, min_req, false, have_best ? &best_seed_mask : nullptr);

            if (ev.seed_area < room_min_px) {
                // Tiny chamber cleanly detached from leaking exterior (e.g. 14x14 eye with 6px gap)!
                if (!have_best && r_core == 0 && any_open_border && T <= 24u &&
                    ev.seed_area >= 10 && ev.other_qual >= 1 && !ev.seed_border) {
                    best_ev = ev;
                    have_best = true;
                    active_min_seed = std::min(ev.seed_area, 16);
                } else if (!have_best && li == 0 && r_core == 0 && any_open_border && T > 4u) {
                    const uint16_t tiny_scales[] = { 4u, 6u };
                    for (uint16_t t_small : tiny_scales) {
                        if (t_small >= T) continue;
                        const int32_t sp_s = climb_seed_to_thresh(seed_idx, t_small);
                        if (sp_s < 0) continue;
                        const ScaleEval ev_s = flood_rooms_at(t_small, sp_s, 10, false, nullptr);
                        if (ev_s.seed_area >= 10 && ev_s.other_qual >= 1 && !ev_s.seed_border) {
                            best_ev = ev_s;
                            have_best = true;
                            active_min_seed = std::min(ev_s.seed_area, 16);
                            break;
                        }
                    }
                }
                break;
            }
            if (ev.other_qual <= 0) continue;

            // Enclosed fill (no border leak): accept narrow gaps (<= 10), dominant-room leaks (>= 1.5x),
            // OR any wider gap whose throat flares sharply on both sides (genuine enclosed gap, not corridor!).
            if (!any_open_border && open_cnt < 250000ULL && static_cast<int32_t>(T) > 10 &&
                ev.max_other_area < (ev.seed_area * 3) / 2) {
                const int32_t bx0 = post_detach ? best_ev.seed_x0 : 0;
                const int32_t by0 = post_detach ? best_ev.seed_y0 : 0;
                const int32_t bx1 = post_detach ? best_ev.seed_x1 : w;
                const int32_t by1 = post_detach ? best_ev.seed_y1 : h;
                if (!split_is_sharp_gap(T, post_detach ? ev.best_other_in_prev_id : -1, bx0, by0, bx1, by1)) {
                    continue;
                }
            }

            bool take = false;
            if (!have_best) {
                take = true;
            } else if (ev.any_other_in_prev_seed) {
                if (best_ev.seed_border) {
                    // Still attached to border: escalate when T severs border or a dominant room out of best_seed,
                    // OR when best_ev is already a legitimate cropped-at-edge chamber (1..2 adjacent edges)
                    // and T cleanly splits another enclosed chamber across a genuine sharp gap!
                    const bool severed_border = !ev.seed_border;
                    const bool severed_major_border = ev.any_other_in_prev_seed_border &&
                                                      ev.max_other_in_prev_seed_area >= ev.seed_area;
                    const bool severed_dominant = (ev.max_other_in_prev_seed_area >= 2 * ev.seed_area) &&
                                                  (ev.seed_area * 2 <= best_ev.seed_area);
                    const uint8_t bem = best_ev.seed_edge_mask;
                    const bool cropped_chamber = (std::popcount(static_cast<unsigned>(bem)) < 3) &&
                                                 ((bem & 3u) != 3u) && ((bem & 12u) != 12u);
                    const bool severed_cropped_sharp = cropped_chamber &&
                        split_is_sharp_gap(T, ev.best_other_in_prev_id,
                                           best_ev.seed_x0, best_ev.seed_y0, best_ev.seed_x1, best_ev.seed_y1);
                    if (severed_border || severed_major_border || severed_dominant || severed_cropped_sharp) {
                        take = true;
                    }
                } else {
                    // Already detached from border: escalate ONLY if a higher T cleanly splits another
                    // substantial enclosed chamber off `best_seed_mask` across a genuine sharp-flaring gap
                    // (fixes mixed narrow-ext + wide-enclosed gaps & chained multi-room leaks)!
                    if (split_is_sharp_gap(T, ev.best_other_in_prev_id,
                                           best_ev.seed_x0, best_ev.seed_y0, best_ev.seed_x1, best_ev.seed_y1)) {
                        take = true;
                    }
                }
            }

            if (take) {
                best_ev = ev;
                have_best = true;
                best_seed_mask.assign(n, 0u);
                const int32_t sy0 = std::max(0, ev.seed_y0);
                const int32_t sy1 = std::min(h, ev.seed_y1);
                const int32_t sx0 = std::max(0, ev.seed_x0);
                const int32_t sx1 = std::min(w, ev.seed_x1);
                for (int32_t y = sy0; y < sy1; ++y) {
                    const size_t ro = static_cast<size_t>(y) * static_cast<size_t>(w);
                    for (int32_t x = sx0; x < sx1; ++x) {
                        if (room[ro + static_cast<size_t>(x)] == 0) best_seed_mask[ro + static_cast<size_t>(x)] = 1u;
                    }
                }
            }
        }

        // Guard against unseparated canvas exterior: if `room[0]` spans opposite canvas edges
        // (Left+Right or Top+Bottom) or touches >= 3 of the 4 canvas edges, morphological opening
        // merged the clicked chamber with the exterior background (e.g. open-ended sleeve/V-cone/C-curve
        // or background click). NEVER peel from the exterior canvas; hand off to Open-Ended Mouth Detector!
        if (have_best && best_ev.seed_border) {
            const uint8_t em = best_ev.seed_edge_mask;
            const int edge_cnt = std::popcount(static_cast<unsigned>(em));
            const bool spans_opposite = ((em & 3u) == 3u) || ((em & 12u) == 12u);
            if (edge_cnt >= 3 || spans_opposite) {
                have_best = false;
            }
        }

        // Re-materialize full-canvas `room[]` at `best_ev.thresh` so all external & adjacent rooms are labeled
        if (have_best) {
            const ScaleEval mat_ev = flood_rooms_at(best_ev.thresh, best_ev.seed_core_p, active_min_seed, false, nullptr);
            if (mat_ev.seed_area < active_min_seed || mat_ev.other_qual <= 0) {
                have_best = false;
            } else {
                best_ev.seed_area = mat_ev.seed_area;
                best_ev.other_qual = mat_ev.other_qual;
            }
        }

        // Shared peel-block mask carried from Phase 3 into Phase 4 border-enclosure check:
        //   bit 0 (kBlkPeel): sealed during Phase-3 peeling (includes near_open / rejected corridors so peel never loops)
        //   bit 1 (kBlkPin):  sealed by an actual emitted leak pin (used by Phase-4 border-enclosure check)
        constexpr uint8_t kBlkPeel = 1u;
        constexpr uint8_t kBlkPin  = 2u;
        std::vector<uint8_t> phase3_blocked;

        // 3. Multi-Hop Iterative Parallel-Gap Peeling from the clicked chamber (`room == 0`)
        //    AND downstream enclosed chambers reached past initial gaps (plus user `Open` passages),
        //    while NEVER walking across the leaked canvas exterior (`room_border != 0`) -> ZERO unrelated-box spam!
        if (have_best && best_ev.other_qual >= 1) {
            out.chosen_thresh = best_ev.thresh;
            out.phase_used   |= 1u;
            const uint16_t T = best_ev.thresh;
            const int32_t max_bkt = static_cast<int32_t>(cap16);

            phase3_blocked.assign(n, 0u);
            auto& peel_blocked = phase3_blocked;
            std::vector<uint16_t> best_cap(n, 0u);
            std::vector<int32_t>  par(n, -1);
            std::vector<int32_t>  touched;
            std::vector<std::vector<int32_t>> buckets(static_cast<size_t>(max_bkt) + 1u);

            auto block_segment_in_peel = [&](double ax_l, double ay_l, double bx_l, double by_l, double rad, uint8_t mask) {
                const auto cells = smart_fill_line_cells(ax_l, ay_l, bx_l, by_l, rad, 0, 0, w, h);
                for (const auto& c : cells) {
                    peel_blocked[static_cast<size_t>(c.y) * static_cast<size_t>(w) + static_cast<size_t>(c.x)] |= mask;
                }
            };

            auto emit_pin_from_path = [&](
                const std::vector<int32_t>& path,
                int32_t lo,
                uint16_t max_thresh,
                int32_t src_room_area,
                int32_t dst_room_area,
                bool    dst_is_border,
                bool    is_hop0,
                auto&&  is_src_px,
                bool&   out_hit_near_open,
                bool&   out_emitted_pin
            ) {
                out_hit_near_open = false;
                out_emitted_pin   = false;

                // Collect bottleneck candidate pixels along `path` (strictly outside source room,
                // within +1 Chamfer unit of `lo` so diagonal steps are evenly represented).
                std::vector<size_t> tie;
                for (size_t q = 0; q < path.size(); ++q) {
                    const int32_t p = path[q];
                    if (is_src_px(p)) continue;
                    if (cdPtr[p] <= static_cast<uint16_t>(std::min<int32_t>(65535, lo + 1))) {
                        tie.push_back(q);
                    }
                }
                if (tie.empty()) {
                    for (size_t q = 0; q < path.size(); ++q) {
                        if (cdPtr[path[q]] <= max_thresh) tie.push_back(q);
                    }
                }
                if (tie.empty()) return;

                // Subsample long wide-gap bottleneck plateaus to <= 32 evenly spaced candidates (< 0.5 ms even at 400 px!)
                if (tie.size() > 32u) {
                    std::vector<size_t> sub;
                    sub.reserve(32u);
                    for (size_t si = 0; si < 32u; ++si) {
                        sub.push_back(tie[(si * (tie.size() - 1u)) / 31u]);
                    }
                    tie.swap(sub);
                }

                const double max_ray   = std::max(24.0, static_cast<double>(lo) * 1.6 + 16.0);
                const double scan_step = (max_ray > 64.0) ? 1.0 : 0.5;
                const size_t span_k    = static_cast<size_t>(std::clamp(lo / 3 + 2, 3, 24));
                std::vector<NarrowCutResult> cuts;
                cuts.reserve(tie.size());
                double least = 1e9;
                for (size_t q : tie) {
                    const int32_t p  = path[q];
                    const int32_t pa = path[std::min(q + span_k, path.size() - 1u)];
                    const int32_t pb = path[(q >= span_k) ? (q - span_k) : 0u];
                    const double fdx = static_cast<double>((pb % w) - (pa % w));
                    const double fdy = static_cast<double>((pb / w) - (pa / w));
                    const auto nc = smart_fill_narrow_cut_open(
                        is_open.data(), w, h,
                        static_cast<double>(p % w) + 0.5,
                        static_cast<double>(p / w) + 0.5,
                        max_ray, fdx, fdy, true, scan_step
                    );
                    if (nc.valid && nc.len < least) least = nc.len;
                    cuts.push_back(nc);
                }

                std::vector<size_t> thin_idx;
                for (size_t k2 = 0; k2 < tie.size(); ++k2) {
                    if (cuts[k2].valid && cuts[k2].len <= least + 0.55) {
                        thin_idx.push_back(k2);
                    }
                }
                if (thin_idx.empty()) {
                    peel_blocked[path[tie[tie.size() >> 1]]] |= kBlkPeel;
                    return;
                }
                const size_t pick_k2 = thin_idx[thin_idx.size() >> 1];
                const size_t bi      = tie[pick_k2];
                const int32_t best   = path[bi];
                NarrowCutResult cut  = cuts[pick_k2];

                const int32_t pa = path[std::min(bi + span_k, path.size() - 1u)];
                const int32_t pb = path[(bi >= span_k) ? (bi - span_k) : 0u];
                const double flow_x = static_cast<double>((pb % w) - (pa % w));
                const double flow_y = static_cast<double>((pb / w) - (pa / w));

                // Re-center the cut onto the exact wall-to-wall midpoint and refine ray cast once!
                double mid_x = static_cast<double>(best % w) + 0.5 + 0.5 * cut.ux * (cut.e1 - cut.e0);
                double mid_y = static_cast<double>(best / w) + 0.5 + 0.5 * cut.uy * (cut.e1 - cut.e0);
                const int32_t rmx_i = std::clamp(static_cast<int32_t>(std::floor(mid_x)), 0, w - 1);
                const int32_t rmy_i = std::clamp(static_cast<int32_t>(std::floor(mid_y)), 0, h - 1);
                if (is_open[static_cast<size_t>(rmy_i) * static_cast<size_t>(w) + static_cast<size_t>(rmx_i)] != 0u) {
                    const auto refined = smart_fill_narrow_cut_open(
                        is_open.data(), w, h, mid_x, mid_y, max_ray, flow_x, flow_y, true
                    );
                    if (refined.valid && refined.len <= cut.len + 0.75) {
                        cut = refined;
                        mid_x = mid_x + 0.5 * cut.ux * (cut.e1 - cut.e0);
                        mid_y = mid_y + 0.5 * cut.uy * (cut.e1 - cut.e0);
                    }
                }
                mid_x = std::clamp(mid_x, 0.5, static_cast<double>(w) - 0.5);
                mid_y = std::clamp(mid_y, 0.5, static_cast<double>(h) - 0.5);

                const double ax_l = mid_x - cut.ux * (cut.e0 + 1.5);
                const double ay_l = mid_y - cut.uy * (cut.e0 + 1.5);
                const double bx_l = mid_x + cut.ux * (cut.e1 + 1.5);
                const double by_l = mid_y + cut.uy * (cut.e1 + 1.5);

                const int32_t mid_xi = std::clamp(static_cast<int32_t>(std::floor(mid_x)), 0, w - 1);
                const int32_t mid_yi = std::clamp(static_cast<int32_t>(std::floor(mid_y)), 0, h - 1);
                const int32_t mid_idx = mid_yi * w + mid_xi;

                // User-placed `Open` (Let Through) passage: skip emitting a pin and NEVER set `kBlkPin`
                // so Phase 4 and downstream hops still explore gaps past the opened passage!
                if (has_ops && (near_open[best] != 0u || near_open[mid_idx] != 0u)) {
                    block_segment_in_peel(ax_l, ay_l, bx_l, by_l, 2.0, kBlkPeel);
                    peel_blocked[best] |= kBlkPeel;
                    out_hit_near_open = true;
                    return;
                }

                // Enclosed-only guards (applied to all Hop-0 enclosed fills AND all downstream non-border transitions):
                //   1) Never place fake gaps anchored on small floating interior islands (freckles/buttons/specks).
                //   2) Reject long constant-width corridors (must flare sharply on both sides when > 10.5px).
                const bool apply_enclosed_guards = (!any_open_border) || (!is_hop0 && !dst_is_border);
                if (apply_enclosed_guards) {
                    if (cut_hits_small_interior_island(mid_x, mid_y, cut)) {
                        block_segment_in_peel(ax_l, ay_l, bx_l, by_l, 2.0, kBlkPeel);
                        peel_blocked[best] |= kBlkPeel;
                        return;
                    }
                    if (cut.len > 10.5) {
                        const bool dom_ok = is_hop0 && (dst_room_area >= (src_room_area * 3) / 2);
                        if (!dom_ok &&
                            !smart_fill_is_sharp_enclosed_gap(is_open.data(), w, h, mid_x, mid_y, cut)) {
                            block_segment_in_peel(ax_l, ay_l, bx_l, by_l, 2.0, kBlkPeel);
                            peel_blocked[best] |= kBlkPeel;
                            return;
                        }
                    }
                }

                // Seal this real passage in `peel_blocked` (`kBlkPeel | kBlkPin`) so subsequent iterations find other gaps!
                block_segment_in_peel(ax_l, ay_l, bx_l, by_l, 2.0, static_cast<uint8_t>(kBlkPeel | kBlkPin));
                peel_blocked[best] |= static_cast<uint8_t>(kBlkPeel | kBlkPin);

                // Deduplicate ONLY if close, NOT separated by a real ink wall, AND either tightly coincident
                // (<= 6px) OR aligned with / lying on the previous pin's cut segment.
                bool dup_near = false;
                for (const auto& prev : out.leak_pins) {
                    const double px_l = prev.center_x() - static_cast<double>(ox);
                    const double py_l = prev.center_y() - static_cast<double>(oy);
                    const double d = std::hypot(mid_x - px_l, mid_y - py_l);
                    const double near_rad = std::max(6.0, 0.45 * static_cast<double>(prev.width_px) + 3.0);
                    if (d <= near_rad) {
                        bool same_opening = (d <= 6.0);
                        if (!same_opening) {
                            const double pvx = prev.bx - prev.ax;
                            const double pvy = prev.by - prev.ay;
                            const double pvl = std::hypot(pvx, pvy);
                            const double par_dot = (pvl > 1e-6)
                                ? std::fabs((cut.ux * pvx + cut.uy * pvy) / pvl) : 1.0;
                            const double seg_d2 = smart_fill_point_to_seg_dist2(
                                mid_x, mid_y,
                                prev.ax - static_cast<double>(ox), prev.ay - static_cast<double>(oy),
                                prev.bx - static_cast<double>(ox), prev.by - static_cast<double>(oy)
                            );
                            same_opening = (par_dot >= 0.72) || (seg_d2 <= 36.0);
                        }
                        if (same_opening &&
                            (d <= 2.5 || !smart_fill_has_wall_between(is_open.data(), w, h, mid_x, mid_y, px_l, py_l))) {
                            dup_near = true;
                            break;
                        }
                    }
                }
                if (dup_near) {
                    if (cut.len <= 16.0) {
                        const auto disc_l = smart_fill_line_cells(
                            mid_x, mid_y, mid_x, mid_y, 0.5 * cut.len + 2.5, 0, 0, w, h
                        );
                        for (const auto& c : disc_l) {
                            peel_blocked[static_cast<size_t>(c.y) * static_cast<size_t>(w) + static_cast<size_t>(c.x)] |=
                                static_cast<uint8_t>(kBlkPeel | kBlkPin);
                        }
                    } else {
                        block_segment_in_peel(
                            mid_x - cut.ux * (cut.e0 + 4.0), mid_y - cut.uy * (cut.e0 + 4.0),
                            mid_x + cut.ux * (cut.e1 + 4.0), mid_y + cut.uy * (cut.e1 + 4.0),
                            4.5, static_cast<uint8_t>(kBlkPeel | kBlkPin)
                        );
                    }
                    return;
                }

                double dx = -cut.uy;
                double dy =  cut.ux;
                if (dx * flow_x + dy * flow_y < 0.0) {
                    dx = -dx;
                    dy = -dy;
                }
                const double ax_c = static_cast<double>(ox) + ax_l;
                const double ay_c = static_cast<double>(oy) + ay_l;
                const double bx_c = static_cast<double>(ox) + bx_l;
                const double by_c = static_cast<double>(oy) + by_l;
                const double cx_c = static_cast<double>(ox) + mid_x;
                const double cy_c = static_cast<double>(oy) + mid_y;

                SmartFillLeakPin pin{};
                pin.x             = ox + mid_xi;
                pin.y             = oy + mid_yi;
                pin.cx            = cx_c;
                pin.cy            = cy_c;
                pin.has_center    = true;
                if (best_ev.seed_core_p >= 0) {
                    pin.room_seed_x   = ox + (best_ev.seed_core_p % w);
                    pin.room_seed_y   = oy + (best_ev.seed_core_p / w);
                    pin.has_room_seed = true;
                }
                pin.width_px      = std::max(1, static_cast<int32_t>(std::lround(cut.len - 0.5)));
                pin.bfs_dist      = (dist[mid_idx] != kUn) ? dist[mid_idx] : dist[best];
                pin.dir_x         = dx;
                pin.dir_y         = dy;
                pin.ax            = ax_c;
                pin.ay            = ay_c;
                pin.bx            = bx_c;
                pin.by            = by_c;
                pin.dam_cells     = smart_fill_centerline_dam_cells(
                    ax_c, ay_c, bx_c, by_c, dx, dy,
                    2.6, 1.0, ox, oy, ox + w, oy + h
                );
                // Upgraded fallback seal: deeper wall anchoring + thicker far-side barrier,
                // still stopping paint along the exact centerline with zero near-side bite.
                pin.disc_cells    = smart_fill_centerline_dam_cells(
                    ax_c, ay_c, bx_c, by_c, dx, dy,
                    4.5, 3.5, ox, oy, ox + w, oy + h
                );
                out.leak_pins.push_back(std::move(pin));
                out_emitted_pin = true;
            };

            // Local O(room_area) collector for any room `rid` using its recorded `room_seed_px[rid]`
            std::vector<int32_t> cur_pixels;
            std::vector<int32_t> cur_frontier;
            std::vector<uint8_t> gather_mark;
            auto gather_room_pixels_and_frontier = [&](int16_t rid) {
                cur_pixels.clear();
                cur_frontier.clear();
                if (rid < 0 || static_cast<size_t>(rid) >= room_seed_px.size()) return;
                const int32_t sp_idx = room_seed_px[static_cast<size_t>(rid)];
                if (sp_idx < 0 || room[static_cast<size_t>(sp_idx)] != rid) return;
                cur_pixels.reserve(static_cast<size_t>(std::max(64, room_area[static_cast<size_t>(rid)])));
                const int32_t rx0 = std::clamp(room_bx0[static_cast<size_t>(rid)], 0, w);
                const int32_t ry0 = std::clamp(room_by0[static_cast<size_t>(rid)], 0, h);
                const int32_t rx1 = std::clamp(room_bx1[static_cast<size_t>(rid)], rx0, w);
                const int32_t ry1 = std::clamp(room_by1[static_cast<size_t>(rid)], ry0, h);
                const int32_t bw  = rx1 - rx0;
                const int32_t bh  = ry1 - ry0;
                if (bw <= 0 || bh <= 0) return;
                gather_mark.assign(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0u);
                const int32_t sx = sp_idx % w;
                const int32_t sy = sp_idx / w;
                span_stack.clear();
                span_stack.push_back(SpanItem{ sy, sx, sx, -1, 0, -1 });
                while (!span_stack.empty()) {
                    const SpanItem sp = span_stack.back();
                    span_stack.pop_back();
                    if (sp.y < ry0 || sp.y >= ry1) continue;
                    const size_t ro  = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                    const size_t mro = static_cast<size_t>(sp.y - ry0) * static_cast<size_t>(bw);
                    const int16_t* rRow = room.data() + ro;
                    uint8_t* mRow = gather_mark.data() + mro;
                    int32_t x = std::max(rx0, sp.x0);
                    const int32_t xe = std::min(rx1 - 1, sp.x1);
                    while (x <= xe) {
                        if (rRow[x] != rid || mRow[x - rx0] != 0u) { ++x; continue; }
                        int32_t lx = x;
                        while (lx > rx0 && rRow[lx - 1] == rid && mRow[lx - 1 - rx0] == 0u) --lx;
                        int32_t rx = x;
                        while (rx + 1 < rx1 && rRow[rx + 1] == rid && mRow[rx + 1 - rx0] == 0u) ++rx;
                        for (int32_t cx = lx; cx <= rx; ++cx) {
                            mRow[cx - rx0] = 1u;
                            const size_t p = ro + static_cast<size_t>(cx);
                            const int32_t pi = static_cast<int32_t>(p);
                            cur_pixels.push_back(pi);
                            if ((cx > 0 && room[p - 1] != rid) || (cx + 1 < w && room[p + 1] != rid) ||
                                (sp.y > 0 && room[p - static_cast<size_t>(w)] != rid) ||
                                (sp.y + 1 < h && room[p + static_cast<size_t>(w)] != rid)) {
                                cur_frontier.push_back(pi);
                            }
                        }
                        auto pushR = [&](int32_t ny) {
                            if (ny < ry0 || ny >= ry1) return;
                            if (ny != sp.py || sp.prx < sp.plx) {
                                span_stack.push_back(SpanItem{ ny, lx, rx, sp.y, lx, rx });
                            } else {
                                if (lx < sp.plx) span_stack.push_back(SpanItem{ ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx });
                                if (rx > sp.prx) span_stack.push_back(SpanItem{ ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx });
                            }
                        };
                        pushR(sp.y - 1);
                        pushR(sp.y + 1);
                        x = rx + 1;
                    }
                }
            };

            // Generic bounded steepest-ascent + plateau escape respecting an arbitrary `allowed_fn(p)`
            auto climb_with_predicate = [&](int32_t start_p, uint16_t thresh, auto&& allowed_fn) -> int32_t {
                if (start_p < 0 || !allowed_fn(start_p)) return -1;
                int32_t cur = start_p;
                for (int outer = 0; outer < 64; ++outer) {
                    for (int step = 0; step < 512; ++step) {
                        if (cdPtr[cur] > thresh) return cur;
                        const int32_t cx = cur % w;
                        const int32_t cy = cur / w;
                        int32_t best_p = -1;
                        uint16_t best_v = cdPtr[cur];
                        for (int32_t dy = -1; dy <= 1; ++dy) {
                            const int32_t ny = cy + dy;
                            if (ny < 0 || ny >= h) continue;
                            const int32_t nro = ny * w;
                            for (int32_t dx = -1; dx <= 1; ++dx) {
                                if (dx == 0 && dy == 0) continue;
                                const int32_t nx = cx + dx;
                                if (nx < 0 || nx >= w) continue;
                                const int32_t np = nro + nx;
                                if (cdPtr[np] > best_v && allowed_fn(np)) {
                                    best_v = cdPtr[np];
                                    best_p = np;
                                }
                            }
                        }
                        if (best_p < 0) break;
                        cur = best_p;
                    }
                    if (cdPtr[cur] > thresh) return cur;

                    const uint16_t cur_v = cdPtr[cur];
                    if (cur_v == 0u) return -1;
                    if (climb_mark.empty()) climb_mark.assign(n, 0u);
                    int32_t higher_p = -1;
                    for (int pass = 0; pass < 2 && higher_p < 0; ++pass) {
                        if (pass == 1 && cur_v < 4u) break;
                        const uint16_t floor_v = (pass == 0) ? cur_v : static_cast<uint16_t>(cur_v - 1u);
                        if (++climb_gen == 0u) {
                            std::fill(climb_mark.begin(), climb_mark.end(), 0u);
                            climb_gen = 1u;
                        }
                        climb_q.clear();
                        climb_q.push_back(cur);
                        climb_mark[static_cast<size_t>(cur)] = climb_gen;
                        size_t qh = 0u;
                        constexpr size_t kMaxLocalPlateau = 16384u;
                        while (qh < climb_q.size() && climb_q.size() < kMaxLocalPlateau && higher_p < 0) {
                            const int32_t p = climb_q[qh++];
                            const int32_t px = p % w;
                            const int32_t py = p / w;
                            for (int32_t dy = -1; dy <= 1 && higher_p < 0; ++dy) {
                                const int32_t ny = py + dy;
                                if (ny < 0 || ny >= h) continue;
                                const int32_t nro = ny * w;
                                for (int32_t dx = -1; dx <= 1; ++dx) {
                                    if (dx == 0 && dy == 0) continue;
                                    const int32_t nx = px + dx;
                                    if (nx < 0 || nx >= w) continue;
                                    const int32_t np = nro + nx;
                                    if (!allowed_fn(np)) continue;
                                    const uint16_t nv = cdPtr[np];
                                    if (nv > cur_v) {
                                        higher_p = np;
                                        break;
                                    }
                                    if (nv >= floor_v && climb_mark[static_cast<size_t>(np)] != climb_gen) {
                                        climb_mark[static_cast<size_t>(np)] = climb_gen;
                                        climb_q.push_back(np);
                                    }
                                }
                            }
                        }
                    }
                    if (higher_p < 0) break;
                    cur = higher_p;
                }
                return (cdPtr[cur] > thresh) ? cur : -1;
            };

            // Multi-hop BFS state over non-border rooms at `T` + deferred probes for border-merged rooms
            constexpr size_t  kMaxLeakPins       = 48u;
            constexpr int32_t kMaxPeelIters      = 96;
            constexpr int32_t kMaxDownstreamHops = 3;
            constexpr size_t  kMaxBorderProbes   = 8u;
            constexpr size_t  kMaxSubSplits      = 8u;

            struct HopRoomItem {
                int16_t  room_id = -1;
                int32_t  hop     = 0;
                int32_t  entry_p = -1;
            };
            struct BorderProbeItem {
                int32_t  p_far      = -1;
                int32_t  hop        = 1;
                uint16_t min_thresh = 8u;
            };

            std::vector<uint8_t> room_visited(room_area.size(), 0u);
            std::vector<HopRoomItem> hop_q;
            std::vector<BorderProbeItem> border_probes;
            hop_q.push_back(HopRoomItem{ 0, 0, best_ev.seed_core_p });
            room_visited[0] = 1u;
            size_t sub_splits_done = 0u;

            for (size_t hqi = 0; hqi < hop_q.size() && out.leak_pins.size() < kMaxLeakPins; ++hqi) {
                const HopRoomItem cur_item = hop_q[hqi];
                const int16_t cur_rid  = cur_item.room_id;
                const int32_t cur_hop  = cur_item.hop;
                const bool    is_hop0  = (cur_hop == 0);
                const int32_t cur_area = room_area[static_cast<size_t>(cur_rid)];
                gather_room_pixels_and_frontier(cur_rid);
                if (cur_pixels.empty() || cur_frontier.empty()) continue;

                const int32_t iter_cap = is_hop0 ? kMaxPeelIters : 24;
                for (int32_t iter = 0; iter < iter_cap && out.leak_pins.size() < kMaxLeakPins; ++iter) {
                    for (int32_t t : touched) {
                        best_cap[t] = 0u;
                        par[t] = -1;
                    }
                    touched.clear();
                    for (auto& b : buckets) b.clear();

                    for (int32_t p : cur_pixels) {
                        best_cap[p] = cap16;
                        touched.push_back(p);
                    }
                    for (int32_t p : cur_frontier) {
                        buckets[static_cast<size_t>(max_bkt)].push_back(p);
                    }

                    int32_t found = -1;
                    int32_t lo = 0;
                    auto is_target_room = [&](int16_t rj) noexcept -> bool {
                        if (rj < 0 || rj == cur_rid) return false;
                        const int32_t req = (rj == 0) ? active_min_seed : room_min_px;
                        return room_area[static_cast<size_t>(rj)] >= req;
                    };

                    for (int32_t cap = max_bkt; cap >= 1 && found < 0; --cap) {
                        auto& b = buckets[static_cast<size_t>(cap)];
                        size_t head = 0;
                        while (head < b.size()) {
                            const int32_t a = b[head++];
                            if (best_cap[a] != static_cast<uint16_t>(cap)) continue;
                            const int16_t ra = room[a];
                            if (is_target_room(ra)) {
                                found = a;
                                lo = cap;
                                break;
                            }
                            const int32_t x = a % w;
                            const int32_t y = a / w;
                            const int32_t nbs[4] = {
                                (x > 0)     ? (a - 1) : -1,
                                (x < w - 1) ? (a + 1) : -1,
                                (y > 0)     ? (a - w) : -1,
                                (y < h - 1) ? (a + w) : -1
                            };
                            for (int32_t j : nbs) {
                                if (j < 0 || cdPtr[j] == 0u || (peel_blocked[j] & kBlkPeel) != 0u) continue;
                                const uint16_t cj = cdPtr[j];
                                const uint16_t nc = (cj < static_cast<uint16_t>(cap)) ? cj : static_cast<uint16_t>(cap);
                                if (nc > best_cap[j]) {
                                    if (best_cap[j] == 0u) touched.push_back(j);
                                    best_cap[j] = nc;
                                    par[j] = a;
                                    if (is_target_room(room[j])) {
                                        found = j;
                                        lo = nc;
                                        break;
                                    }
                                    buckets[static_cast<size_t>(nc)].push_back(j);
                                }
                            }
                            if (found < 0 && has_h8 && cdPtr[a] <= 3u) {
                                static constexpr int32_t kDiag[4][2] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} };
                                for (const auto& d : kDiag) {
                                    const int32_t nx = x + d[0];
                                    const int32_t ny = y + d[1];
                                    if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                                    const int32_t j = ny * w + nx;
                                    if (cdPtr[j] == 0u || (peel_blocked[j] & kBlkPeel) != 0u) continue;
                                    const int32_t f1 = y * w + nx;
                                    const int32_t f2 = ny * w + x;
                                    if (cdPtr[f1] != 0u || cdPtr[f2] != 0u ||
                                        (peel_blocked[f1] & kBlkPeel) != 0u || (peel_blocked[f2] & kBlkPeel) != 0u) continue;
                                    const uint8_t h1 = h8Ptr[f1];
                                    const uint8_t h2 = h8Ptr[f2];
                                    if (std::min(h1, h2) > 128u) continue;
                                    if (dist[f1] == kUn && dist[f2] == kUn) continue;
                                    const uint16_t nc = std::min<uint16_t>(cdPtr[j], static_cast<uint16_t>(cap));
                                    if (nc > best_cap[j]) {
                                        if (best_cap[j] == 0u) touched.push_back(j);
                                        best_cap[j] = nc;
                                        par[j] = a;
                                        if (is_target_room(room[j])) {
                                            found = j;
                                            lo = nc;
                                            break;
                                        }
                                        buckets[static_cast<size_t>(nc)].push_back(j);
                                    }
                                }
                            }
                            if (found >= 0) break;
                        }
                    }

                    if (found < 0 || lo <= 0 || lo > static_cast<int32_t>(T)) break;

                    // Backtrack strictly until we re-enter `cur_rid`
                    std::vector<int32_t> path;
                    for (int32_t j = found; j >= 0 && path.size() < 200000u; j = par[j]) {
                        path.push_back(j);
                        if (room[j] == cur_rid) break;
                    }
                    if (path.size() < 2u || room[path.back()] != cur_rid) break;

                    const int16_t dst_rid    = room[static_cast<size_t>(found)];
                    const int32_t dst_area   = (dst_rid >= 0) ? room_area[static_cast<size_t>(dst_rid)] : 0;
                    const bool    dst_border = (dst_rid >= 0) && (room_border[static_cast<size_t>(dst_rid)] != 0u);
                    bool hit_near_open = false;
                    bool emitted_pin   = false;
                    emit_pin_from_path(
                        path, lo, T, cur_area, dst_area, dst_border, is_hop0,
                        [&](int32_t p) noexcept { return room[static_cast<size_t>(p)] == cur_rid; },
                        hit_near_open, emitted_pin
                    );

                    // Queue downstream chambers past this gap (or user `Open` passage) up to kMaxDownstreamHops!
                    if ((emitted_pin || hit_near_open) && cur_hop < kMaxDownstreamHops && dst_rid > 0) {
                        if (!dst_border) {
                            if (room_visited[static_cast<size_t>(dst_rid)] == 0u) {
                                room_visited[static_cast<size_t>(dst_rid)] = 1u;
                                hop_q.push_back(HopRoomItem{ dst_rid, cur_hop + 1, found });
                            }
                        } else if (r_core == 0 && border_probes.size() < kMaxBorderProbes) {
                            border_probes.push_back(BorderProbeItem{
                                found, cur_hop + 1, static_cast<uint16_t>(T + 1u)
                            });
                        }
                    }
                }

                // Case D2a: Non-border downstream room `cur_rid > 0` may itself contain two sub-chambers
                // separated by a WIDER sharp enclosed gap `T_sub > T` (e.g., 18px initial gap -> 24px next gap).
                // Runs strictly inside `cur_rid`'s tight bounding box (< 0.2 ms) with sharp-gap verification!
                if (!is_hop0 && r_core == 0 && cur_hop <= kMaxDownstreamHops &&
                    room_border[static_cast<size_t>(cur_rid)] == 0u &&
                    cur_area >= room_min_px * 2 &&
                    sub_splits_done < kMaxSubSplits &&
                    out.leak_pins.size() < kMaxLeakPins) {
                    const int32_t rx0 = std::clamp(room_bx0[static_cast<size_t>(cur_rid)], 0, w);
                    const int32_t ry0 = std::clamp(room_by0[static_cast<size_t>(cur_rid)], 0, h);
                    const int32_t rx1 = std::clamp(room_bx1[static_cast<size_t>(cur_rid)], rx0, w);
                    const int32_t ry1 = std::clamp(room_by1[static_cast<size_t>(cur_rid)], ry0, h);
                    const int32_t bw  = rx1 - rx0;
                    const int32_t bh  = ry1 - ry0;
                    if (bw > 0 && bh > 0 && static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh) <= 2097152ULL) {
                        std::vector<int16_t> sub_rm(static_cast<size_t>(bw) * static_cast<size_t>(bh), int16_t{-1});
                        std::vector<int32_t> sub_area;
                        std::vector<int32_t> sub_seed_px;
                        auto in_cur_rid = [&](int32_t p) noexcept -> bool {
                            return room[static_cast<size_t>(p)] == cur_rid &&
                                   (peel_blocked[static_cast<size_t>(p)] & kBlkPeel) == 0u;
                        };
                        const int32_t start_p = (cur_item.entry_p >= 0 && in_cur_rid(cur_item.entry_p))
                            ? cur_item.entry_p : room_seed_px[static_cast<size_t>(cur_rid)];

                        for (uint16_t T_sub : ladder) {
                            if (T_sub <= T) continue;
                            const int32_t sc = climb_with_predicate(start_p, T_sub, in_cur_rid);
                            if (sc < 0) break;

                            std::fill(sub_rm.begin(), sub_rm.end(), int16_t{-1});
                            sub_area.clear();
                            sub_seed_px.clear();

                            auto flood_sub = [&](int32_t sx, int32_t sy) -> int16_t {
                                if (sub_area.size() >= 1024u) return int16_t{-1};
                                const int16_t sid = static_cast<int16_t>(sub_area.size());
                                int32_t area = 0;
                                span_stack.clear();
                                span_stack.push_back(SpanItem{ sy, sx, sx, -1, 0, -1 });
                                while (!span_stack.empty()) {
                                    const SpanItem sp = span_stack.back();
                                    span_stack.pop_back();
                                    if (sp.y < ry0 || sp.y >= ry1) continue;
                                    const size_t ro  = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                                    const size_t sro = static_cast<size_t>(sp.y - ry0) * static_cast<size_t>(bw);
                                    int32_t x = std::max(rx0, sp.x0);
                                    const int32_t xe = std::min(rx1 - 1, sp.x1);
                                    while (x <= xe) {
                                        const size_t p = ro + static_cast<size_t>(x);
                                        if (room[p] != cur_rid || cdPtr[p] <= T_sub ||
                                            (peel_blocked[p] & kBlkPeel) != 0u ||
                                            sub_rm[sro + static_cast<size_t>(x - rx0)] >= 0) {
                                            ++x; continue;
                                        }
                                        int32_t lx = x;
                                        while (lx > rx0) {
                                            const size_t lp = ro + static_cast<size_t>(lx - 1);
                                            if (room[lp] != cur_rid || cdPtr[lp] <= T_sub ||
                                                (peel_blocked[lp] & kBlkPeel) != 0u ||
                                                sub_rm[sro + static_cast<size_t>(lx - 1 - rx0)] >= 0) break;
                                            --lx;
                                        }
                                        int32_t rx = x;
                                        while (rx + 1 < rx1) {
                                            const size_t rp = ro + static_cast<size_t>(rx + 1);
                                            if (room[rp] != cur_rid || cdPtr[rp] <= T_sub ||
                                                (peel_blocked[rp] & kBlkPeel) != 0u ||
                                                sub_rm[sro + static_cast<size_t>(rx + 1 - rx0)] >= 0) break;
                                            ++rx;
                                        }
                                        for (int32_t cx = lx; cx <= rx; ++cx) {
                                            sub_rm[sro + static_cast<size_t>(cx - rx0)] = sid;
                                        }
                                        area += (rx - lx + 1);
                                        auto pushR = [&](int32_t ny) {
                                            if (ny < ry0 || ny >= ry1) return;
                                            if (ny != sp.py || sp.prx < sp.plx) {
                                                span_stack.push_back(SpanItem{ ny, lx, rx, sp.y, lx, rx });
                                            } else {
                                                if (lx < sp.plx) span_stack.push_back(SpanItem{ ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx });
                                                if (rx > sp.prx) span_stack.push_back(SpanItem{ ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx });
                                            }
                                        };
                                        pushR(sp.y - 1);
                                        pushR(sp.y + 1);
                                        x = rx + 1;
                                    }
                                }
                                sub_area.push_back(area);
                                sub_seed_px.push_back(sy * w + sx);
                                return sid;
                            };

                            const int16_t s0 = flood_sub(sc % w, sc / w);
                            if (s0 != 0 || sub_area[0] < room_min_px) break;

                            int32_t sub_other_qual = 0;
                            for (int32_t yy = ry0; yy < ry1; ++yy) {
                                const size_t ro  = static_cast<size_t>(yy) * static_cast<size_t>(w);
                                const size_t sro = static_cast<size_t>(yy - ry0) * static_cast<size_t>(bw);
                                for (int32_t xx = rx0; xx < rx1; ++xx) {
                                    const size_t p = ro + static_cast<size_t>(xx);
                                    if (room[p] == cur_rid && cdPtr[p] > T_sub &&
                                        (peel_blocked[p] & kBlkPeel) == 0u &&
                                        sub_rm[sro + static_cast<size_t>(xx - rx0)] < 0) {
                                        const int16_t id = flood_sub(xx, yy);
                                        if (id > 0 && sub_area[static_cast<size_t>(id)] >= room_min_px) {
                                            ++sub_other_qual;
                                        }
                                    }
                                }
                            }
                            if (sub_other_qual <= 0) continue;

                            auto get_sub_rm = [&](int32_t p) noexcept -> int16_t {
                                const int32_t px = p % w;
                                const int32_t py = p / w;
                                if (px < rx0 || px >= rx1 || py < ry0 || py >= ry1) return int16_t{-1};
                                return sub_rm[static_cast<size_t>(py - ry0) * static_cast<size_t>(bw) + static_cast<size_t>(px - rx0)];
                            };

                            std::vector<uint8_t> sub_vis(sub_area.size(), 0u);
                            std::vector<int16_t> sub_q;
                            sub_q.push_back(0);
                            sub_vis[0] = 1u;
                            bool emitted_any_sub = false;

                            for (size_t sqi = 0; sqi < sub_q.size() && out.leak_pins.size() < kMaxLeakPins; ++sqi) {
                                const int16_t csub = sub_q[sqi];
                                std::vector<int32_t> spx;
                                std::vector<int32_t> sfr;
                                spx.reserve(static_cast<size_t>(sub_area[static_cast<size_t>(csub)]));
                                for (int32_t yy = ry0; yy < ry1; ++yy) {
                                    const size_t sro = static_cast<size_t>(yy - ry0) * static_cast<size_t>(bw);
                                    const int32_t ro = yy * w;
                                    for (int32_t xx = rx0; xx < rx1; ++xx) {
                                        if (sub_rm[sro + static_cast<size_t>(xx - rx0)] != csub) continue;
                                        const int32_t pi = ro + xx;
                                        spx.push_back(pi);
                                        const bool edge =
                                            (xx == rx0 || sub_rm[sro + static_cast<size_t>(xx - 1 - rx0)] != csub) ||
                                            (xx + 1 == rx1 || sub_rm[sro + static_cast<size_t>(xx + 1 - rx0)] != csub) ||
                                            (yy == ry0 || sub_rm[sro - static_cast<size_t>(bw) + static_cast<size_t>(xx - rx0)] != csub) ||
                                            (yy + 1 == ry1 || sub_rm[sro + static_cast<size_t>(bw) + static_cast<size_t>(xx - rx0)] != csub);
                                        if (edge) sfr.push_back(pi);
                                    }
                                }
                                if (spx.empty() || sfr.empty()) continue;

                                for (int32_t siter = 0; siter < 12 && out.leak_pins.size() < kMaxLeakPins; ++siter) {
                                    for (int32_t t : touched) {
                                        best_cap[t] = 0u;
                                        par[t] = -1;
                                    }
                                    touched.clear();
                                    for (auto& b : buckets) b.clear();
                                    for (int32_t p : spx) {
                                        best_cap[p] = cap16;
                                        touched.push_back(p);
                                    }
                                    for (int32_t p : sfr) {
                                        buckets[static_cast<size_t>(max_bkt)].push_back(p);
                                    }
                                    int32_t sfound = -1;
                                    int32_t slo = 0;
                                    for (int32_t cap = max_bkt; cap >= 1 && sfound < 0; --cap) {
                                        auto& b = buckets[static_cast<size_t>(cap)];
                                        size_t head = 0;
                                        while (head < b.size()) {
                                            const int32_t a = b[head++];
                                            if (best_cap[a] != static_cast<uint16_t>(cap)) continue;
                                            const int16_t sa = get_sub_rm(a);
                                            if (sa >= 0 && sa != csub && sub_area[static_cast<size_t>(sa)] >= room_min_px) {
                                                sfound = a;
                                                slo = cap;
                                                break;
                                            }
                                            const int32_t x = a % w;
                                            const int32_t y = a / w;
                                            const int32_t nbs[4] = {
                                                (x > rx0)     ? (a - 1) : -1,
                                                (x + 1 < rx1) ? (a + 1) : -1,
                                                (y > ry0)     ? (a - w) : -1,
                                                (y + 1 < ry1) ? (a + w) : -1
                                            };
                                            for (int32_t j : nbs) {
                                                if (j < 0 || room[static_cast<size_t>(j)] != cur_rid ||
                                                    cdPtr[j] == 0u || (peel_blocked[j] & kBlkPeel) != 0u) continue;
                                                const uint16_t nc = std::min<uint16_t>(cdPtr[j], static_cast<uint16_t>(cap));
                                                if (nc > best_cap[j]) {
                                                    if (best_cap[j] == 0u) touched.push_back(j);
                                                    best_cap[j] = nc;
                                                    par[j] = a;
                                                    const int16_t sj = get_sub_rm(j);
                                                    if (sj >= 0 && sj != csub && sub_area[static_cast<size_t>(sj)] >= room_min_px) {
                                                        sfound = j;
                                                        slo = nc;
                                                        break;
                                                    }
                                                    buckets[static_cast<size_t>(nc)].push_back(j);
                                                }
                                            }
                                            if (sfound >= 0) break;
                                        }
                                    }
                                    if (sfound < 0 || slo <= 0 || slo > static_cast<int32_t>(T_sub)) break;

                                    std::vector<int32_t> spath;
                                    for (int32_t j = sfound; j >= 0 && spath.size() < 200000u; j = par[j]) {
                                        spath.push_back(j);
                                        if (get_sub_rm(j) == csub) break;
                                    }
                                    if (spath.size() < 2u || get_sub_rm(spath.back()) != csub) break;

                                    const int16_t dsub = get_sub_rm(sfound);
                                    const int32_t dsub_area = (dsub >= 0) ? sub_area[static_cast<size_t>(dsub)] : 0;
                                    bool hit_no = false, em_pin = false;
                                    emit_pin_from_path(
                                        spath, slo, T_sub, sub_area[static_cast<size_t>(csub)],
                                        dsub_area, false, false,
                                        [&](int32_t p) noexcept { return get_sub_rm(p) == csub; },
                                        hit_no, em_pin
                                    );
                                    if (em_pin) emitted_any_sub = true;
                                    if ((em_pin || hit_no) && dsub >= 0 && sub_vis[static_cast<size_t>(dsub)] == 0u &&
                                        sub_q.size() < 8u) {
                                        sub_vis[static_cast<size_t>(dsub)] = 1u;
                                        sub_q.push_back(dsub);
                                    }
                                }
                            }
                            if (emitted_any_sub) {
                                ++sub_splits_done;
                                break;
                            }
                        }
                    }
                }
            }

            // Case D2b: Border-merged intermediate chambers (`border_probes`).
            // Handles e.g. Room A --12px--> Room B --48px--> Exterior where Room B was merged with the exterior
            // at T=12 because G2 > T! Strictly requires a detached non-border chamber (!touched_border) right next
            // to `bp.p_far` -> GUARANTEED zero false positives on open exterior or unrelated boxes (Test 7c)!
            if (r_core == 0 && !border_probes.empty() && out.leak_pins.size() < kMaxLeakPins) {
                std::vector<uint32_t> sub_mark(n, 0u);
                std::vector<uint8_t>  sub_done(n, 0u);
                uint32_t sub_gen = 0u;
                std::vector<int32_t> sub_px;
                std::vector<int32_t> sub_fr;
                std::vector<int32_t> loc_q;
                std::vector<int32_t> loc_dist;

                auto is_probe_allowed = [&](int32_t p) noexcept -> bool {
                    if (cdPtr[p] == 0u || (peel_blocked[p] & kBlkPeel) != 0u || sub_done[static_cast<size_t>(p)] != 0u) {
                        return false;
                    }
                    const int16_t rp = room[static_cast<size_t>(p)];
                    return !(rp >= 0 && room_visited[static_cast<size_t>(rp)] != 0u);
                };

                for (size_t bpi = 0; bpi < border_probes.size() && out.leak_pins.size() < kMaxLeakPins; ++bpi) {
                    const BorderProbeItem bp = border_probes[bpi];
                    if (bp.p_far < 0 || !is_probe_allowed(bp.p_far)) continue;

                    for (uint16_t T_sub : ladder) {
                        if (T_sub < bp.min_thresh) continue;
                        const int32_t core_p = climb_with_predicate(bp.p_far, T_sub, is_probe_allowed);
                        if (core_p < 0) break;

                        if (++sub_gen == 0u) {
                            std::fill(sub_mark.begin(), sub_mark.end(), 0u);
                            sub_gen = 1u;
                        }
                        sub_px.clear();
                        bool touched_border = false;
                        span_stack.clear();
                        span_stack.push_back(SpanItem{ core_p / w, core_p % w, core_p % w, -1, 0, -1 });
                        while (!span_stack.empty() && !touched_border) {
                            const SpanItem sp = span_stack.back();
                            span_stack.pop_back();
                            if (sp.y == 0 || sp.y == h - 1) { touched_border = true; break; }
                            const size_t ro = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                            int32_t x = sp.x0;
                            while (x <= sp.x1) {
                                const int32_t pi = static_cast<int32_t>(ro) + x;
                                if (cdPtr[pi] <= T_sub || sub_mark[static_cast<size_t>(pi)] == sub_gen || !is_probe_allowed(pi)) {
                                    ++x; continue;
                                }
                                int32_t lx = x;
                                while (lx > 0) {
                                    const int32_t lpi = static_cast<int32_t>(ro) + (lx - 1);
                                    if (cdPtr[lpi] <= T_sub || sub_mark[static_cast<size_t>(lpi)] == sub_gen || !is_probe_allowed(lpi)) break;
                                    --lx;
                                }
                                int32_t rx = x;
                                while (rx + 1 < w) {
                                    const int32_t rpi = static_cast<int32_t>(ro) + (rx + 1);
                                    if (cdPtr[rpi] <= T_sub || sub_mark[static_cast<size_t>(rpi)] == sub_gen || !is_probe_allowed(rpi)) break;
                                    ++rx;
                                }
                                if (lx == 0 || rx == w - 1) { touched_border = true; break; }
                                for (int32_t cx = lx; cx <= rx; ++cx) {
                                    const size_t cp = ro + static_cast<size_t>(cx);
                                    sub_mark[cp] = sub_gen;
                                    sub_px.push_back(static_cast<int32_t>(cp));
                                }
                                if (static_cast<uint64_t>(sub_px.size()) * 2ULL >= open_cnt) {
                                    touched_border = true;
                                    break;
                                }
                                auto pushR = [&](int32_t ny) {
                                    if (ny < 0 || ny >= h) return;
                                    if (ny != sp.py || sp.prx < sp.plx) {
                                        span_stack.push_back(SpanItem{ ny, lx, rx, sp.y, lx, rx });
                                    } else {
                                        if (lx < sp.plx) span_stack.push_back(SpanItem{ ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx });
                                        if (rx > sp.prx) span_stack.push_back(SpanItem{ ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx });
                                    }
                                };
                                pushR(sp.y - 1);
                                pushR(sp.y + 1);
                                x = rx + 1;
                            }
                        }
                        if (touched_border) continue;
                        if (static_cast<int32_t>(sub_px.size()) < room_min_px) break;

                        // Strict locality check: `bp.p_far` must reach `sub_px` via a short open path
                        // within `T_sub + 24` steps without crossing walls, peel blocks, or canvas borders!
                        bool local_ok = (sub_mark[static_cast<size_t>(bp.p_far)] == sub_gen);
                        if (!local_ok) {
                            if (climb_mark.empty()) climb_mark.assign(n, 0u);
                            if (++climb_gen == 0u) {
                                std::fill(climb_mark.begin(), climb_mark.end(), 0u);
                                climb_gen = 1u;
                            }
                            loc_q.clear();
                            loc_dist.clear();
                            loc_q.push_back(bp.p_far);
                            loc_dist.push_back(0);
                            climb_mark[static_cast<size_t>(bp.p_far)] = climb_gen;
                            const int32_t max_steps = static_cast<int32_t>(T_sub) + 24;
                            size_t qh = 0u;
                            while (qh < loc_q.size() && loc_q.size() < 16384u && !local_ok) {
                                const int32_t p = loc_q[qh];
                                const int32_t d = loc_dist[qh++];
                                if (d >= max_steps) continue;
                                const int32_t px = p % w;
                                const int32_t py = p / w;
                                if (px == 0 || px == w - 1 || py == 0 || py == h - 1) continue;
                                const int32_t nbs[4] = { p - 1, p + 1, p - w, p + w };
                                for (int32_t nb : nbs) {
                                    if (sub_mark[static_cast<size_t>(nb)] == sub_gen) {
                                        local_ok = true;
                                        break;
                                    }
                                    if (climb_mark[static_cast<size_t>(nb)] != climb_gen && is_probe_allowed(nb)) {
                                        climb_mark[static_cast<size_t>(nb)] = climb_gen;
                                        loc_q.push_back(nb);
                                        loc_dist.push_back(d + 1);
                                    }
                                }
                            }
                        }
                        if (!local_ok) continue;

                        // Build frontier of this detached intermediate chamber and peel all gaps exiting it!
                        sub_fr.clear();
                        for (int32_t pi : sub_px) {
                            const int32_t px = pi % w;
                            const int32_t py = pi / w;
                            if ((px > 0 && sub_mark[static_cast<size_t>(pi - 1)] != sub_gen) ||
                                (px + 1 < w && sub_mark[static_cast<size_t>(pi + 1)] != sub_gen) ||
                                (py > 0 && sub_mark[static_cast<size_t>(pi - w)] != sub_gen) ||
                                (py + 1 < h && sub_mark[static_cast<size_t>(pi + w)] != sub_gen)) {
                                sub_fr.push_back(pi);
                            }
                        }

                        for (int32_t piter = 0; piter < 16 && out.leak_pins.size() < kMaxLeakPins; ++piter) {
                            for (int32_t t : touched) {
                                best_cap[t] = 0u;
                                par[t] = -1;
                            }
                            touched.clear();
                            for (auto& b : buckets) b.clear();
                            for (int32_t p : sub_px) {
                                best_cap[p] = cap16;
                                touched.push_back(p);
                            }
                            for (int32_t p : sub_fr) {
                                buckets[static_cast<size_t>(max_bkt)].push_back(p);
                            }

                            int32_t pfound = -1;
                            int32_t plo = 0;
                            auto is_sub_target = [&](int32_t j) noexcept -> bool {
                                return sub_mark[static_cast<size_t>(j)] != sub_gen &&
                                       cdPtr[j] > T_sub && is_probe_allowed(j);
                            };

                            for (int32_t cap = max_bkt; cap >= 1 && pfound < 0; --cap) {
                                auto& b = buckets[static_cast<size_t>(cap)];
                                size_t head = 0;
                                while (head < b.size()) {
                                    const int32_t a = b[head++];
                                    if (best_cap[a] != static_cast<uint16_t>(cap)) continue;
                                    if (is_sub_target(a)) {
                                        pfound = a;
                                        plo = cap;
                                        break;
                                    }
                                    const int32_t x = a % w;
                                    const int32_t y = a / w;
                                    const int32_t nbs[4] = {
                                        (x > 0)     ? (a - 1) : -1,
                                        (x < w - 1) ? (a + 1) : -1,
                                        (y > 0)     ? (a - w) : -1,
                                        (y < h - 1) ? (a + w) : -1
                                    };
                                    for (int32_t j : nbs) {
                                        if (j < 0 || !is_probe_allowed(j)) continue;
                                        const uint16_t nc = std::min<uint16_t>(cdPtr[j], static_cast<uint16_t>(cap));
                                        if (nc > best_cap[j]) {
                                            if (best_cap[j] == 0u) touched.push_back(j);
                                            best_cap[j] = nc;
                                            par[j] = a;
                                            if (is_sub_target(j)) {
                                                pfound = j;
                                                plo = nc;
                                                break;
                                            }
                                            buckets[static_cast<size_t>(nc)].push_back(j);
                                        }
                                    }
                                    if (pfound >= 0) break;
                                }
                            }
                            if (pfound < 0 || plo <= 0 || plo > static_cast<int32_t>(T_sub)) break;

                            std::vector<int32_t> ppath;
                            for (int32_t j = pfound; j >= 0 && ppath.size() < 200000u; j = par[j]) {
                                ppath.push_back(j);
                                if (sub_mark[static_cast<size_t>(j)] == sub_gen) break;
                            }
                            if (ppath.size() < 2u || sub_mark[static_cast<size_t>(ppath.back())] != sub_gen) break;

                            const int16_t dst_rid    = room[static_cast<size_t>(pfound)];
                            const bool    dst_border = (dst_rid >= 0) && (room_border[static_cast<size_t>(dst_rid)] != 0u);
                            bool hit_no = false, em_pin = false;
                            emit_pin_from_path(
                                ppath, plo, T_sub, static_cast<int32_t>(sub_px.size()),
                                0, dst_border, false,
                                [&](int32_t p) noexcept { return sub_mark[static_cast<size_t>(p)] == sub_gen; },
                                hit_no, em_pin
                            );
                            if ((em_pin || hit_no) && bp.hop < kMaxDownstreamHops &&
                                border_probes.size() < kMaxBorderProbes) {
                                border_probes.push_back(BorderProbeItem{ pfound, bp.hop + 1, 8u });
                            }
                        }

                        for (int32_t pi : sub_px) sub_done[static_cast<size_t>(pi)] = 1u;
                        break;
                    }
                }
            }

            // If Close Gap (`eff_gap > 0`) fell back to gap=0 because a wider (> eff_gap) leak escaped,
            // omit smaller openings (`width <= eff_gap - 2`) that Close Gap auto-seals once the wider leak is dammed.
            if (eff_gap >= 4 && out.leak_pins.size() > 1u) {
                bool has_wide = false;
                for (const auto& p : out.leak_pins) {
                    if (p.width_px > eff_gap) { has_wide = true; break; }
                }
                if (has_wide) {
                    std::erase_if(out.leak_pins, [eff_gap](const SmartFillLeakPin& p) {
                        return p.width_px <= eff_gap - 2;
                    });
                }
            }
        }

        // 4. Open-Ended Mouth & Remaining-Border-Leak Peeler:
        //    Runs whenever a border-leaking fill (`any_open_border`) either produced 0 Phase-3 pins
        //    (e.g. wide mouth >= interior width, open sleeve/V-cone/ribbon) OR STILL reaches the canvas
        //    border after sealing every Phase-3 pin (mixed narrow gap + wide open mouth!).
        //    Uses BOTH open-sky breakout AND sharp exterior flare-out breakout so large `max_gap_px`
        //    settings (e.g. 512 px) never blow past a real gap into surrounding character lineart!
        if (any_open_border && r_core == 0) {
            // Quick check: if Phase 3 already sealed seed_idx away from the canvas border, skip Phase 4!
            bool still_leaks_to_border = out.leak_pins.empty();
            if (!still_leaks_to_border && !phase3_blocked.empty()) {
                std::vector<uint8_t> vchk(n, 0u);
                std::vector<int32_t> qchk;
                qchk.reserve(4096);
                const int32_t chk_seed = ((phase3_blocked[static_cast<size_t>(seed_idx)] & kBlkPin) == 0u)
                    ? seed_idx
                    : ((have_best && best_ev.seed_core_p >= 0 &&
                        (phase3_blocked[static_cast<size_t>(best_ev.seed_core_p)] & kBlkPin) == 0u)
                       ? best_ev.seed_core_p : -1);
                if (chk_seed >= 0) {
                    vchk[static_cast<size_t>(chk_seed)] = 1u;
                    qchk.push_back(chk_seed);
                } else {
                    still_leaks_to_border = true;
                }
                size_t qh = 0u;
                while (qh < qchk.size() && !still_leaks_to_border) {
                    const int32_t a = qchk[qh++];
                    const int32_t x = a % w;
                    const int32_t y = a / w;
                    if (x == 0 || x == w - 1 || y == 0 || y == h - 1) {
                        still_leaks_to_border = true;
                        break;
                    }
                    const int32_t nbs[4] = { a - 1, a + 1, a - w, a + w };
                    for (int32_t j : nbs) {
                        if (is_open[static_cast<size_t>(j)] == 0u ||
                            (phase3_blocked[static_cast<size_t>(j)] & kBlkPin) != 0u ||
                            vchk[static_cast<size_t>(j)] != 0u) continue;
                        vchk[static_cast<size_t>(j)] = 1u;
                        qchk.push_back(j);
                    }
                    if (has_h8 && cdPtr[a] <= 3u) {
                        static constexpr int32_t kDiag[4][2] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} };
                        for (const auto& d : kDiag) {
                            const int32_t nx = x + d[0];
                            const int32_t ny = y + d[1];
                            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                            const int32_t j = ny * w + nx;
                            if (is_open[static_cast<size_t>(j)] == 0u ||
                                (phase3_blocked[static_cast<size_t>(j)] & kBlkPin) != 0u ||
                                vchk[static_cast<size_t>(j)] != 0u) continue;
                            const int32_t f1 = y * w + nx;
                            const int32_t f2 = ny * w + x;
                            if (is_open[static_cast<size_t>(f1)] != 0u || is_open[static_cast<size_t>(f2)] != 0u) continue;
                            if ((phase3_blocked[static_cast<size_t>(f1)] & kBlkPin) != 0u ||
                                (phase3_blocked[static_cast<size_t>(f2)] & kBlkPin) != 0u) continue;
                            if (std::min(h8Ptr[f1], h8Ptr[f2]) > 128u) continue;
                            if (dist[f1] == kUn && dist[f2] == kUn) continue;
                            vchk[static_cast<size_t>(j)] = 1u;
                            qchk.push_back(j);
                        }
                    }
                }
                if (!still_leaks_to_border) {
                    out.border_sealed = true;
                }
            }

            if (still_leaks_to_border) {
                constexpr double kPi = 3.14159265358979323846;
                const double seed_fx = static_cast<double>(seed_idx % w) + 0.5;
                const double seed_fy = static_cast<double>(seed_idx / w) + 0.5;
                const double enc_ray = std::max(256.0, static_cast<double>(eff_max_gap) * 1.5);
                int hit_rays = 0;
                for (int a = 0; a < 32; ++a) {
                    const double th = static_cast<double>(a) * (2.0 * kPi / 32.0);
                    const double ux = std::cos(th);
                    const double uy = std::sin(th);
                    for (double q = 1.0; q <= enc_ray; q += 1.5) {
                        const int32_t xx = static_cast<int32_t>(std::floor(seed_fx + ux * q));
                        const int32_t yy = static_cast<int32_t>(std::floor(seed_fy + uy * q));
                        if (xx < 0 || yy < 0 || xx >= w || yy >= h) break;
                        if (is_open[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)] == 0u) {
                            ++hit_rays;
                            break;
                        }
                    }
                }
                // Require >= 37.5% angular wall enclosure (or already confirmed chamber from Phase 3)
                // plus strict final enclosure proof below so open-background clicks still emit 0 pins!
                if (hit_rays >= 12 || !out.leak_pins.empty()) {
                    std::vector<uint8_t> mouth_blocked(n, 0u);
                    if (!phase3_blocked.empty()) {
                        for (size_t i = 0; i < n; ++i) {
                            if ((phase3_blocked[i] & kBlkPin) != 0u) mouth_blocked[i] = 1u;
                        }
                    }
                    std::vector<int32_t> mpar(n, -1);
                    std::vector<int32_t> mvis_list;
                    std::vector<int32_t> mq;
                    std::vector<SmartFillLeakPin> cand_pins;
                    bool sealed_from_border = false;
                    uint64_t final_enclosed_area = 0ULL;

                    const double mouth_max_ray = static_cast<double>(eff_max_gap) + 24.0;
                    const double mouth_max_len = static_cast<double>(eff_max_gap) + 8.0;
                    const double mouth_step = (mouth_max_ray > 96.0) ? 1.0 : 0.5;

                    constexpr int32_t kMaxOpenMouths = 16;
                    for (int32_t miter = 0; miter <= kMaxOpenMouths; ++miter) {
                        for (int32_t v : mvis_list) mpar[static_cast<size_t>(v)] = -1;
                        mvis_list.clear();
                        mq.clear();
                        if (mouth_blocked[static_cast<size_t>(seed_idx)] != 0u) break;

                        mpar[static_cast<size_t>(seed_idx)] = seed_idx;
                        mvis_list.push_back(seed_idx);
                        mq.push_back(seed_idx);

                        int32_t border_hit = -1;
                        size_t qh = 0u;
                        while (qh < mq.size() && border_hit < 0) {
                            const int32_t a = mq[qh++];
                            const int32_t x = a % w;
                            const int32_t y = a / w;
                            if (x == 0 || x == w - 1 || y == 0 || y == h - 1) {
                                border_hit = a;
                                break;
                            }
                            const int32_t nbs[4] = { a - 1, a + 1, a - w, a + w };
                            for (int32_t j : nbs) {
                                if (is_open[static_cast<size_t>(j)] == 0u ||
                                    mouth_blocked[static_cast<size_t>(j)] != 0u ||
                                    mpar[static_cast<size_t>(j)] >= 0) continue;
                                mpar[static_cast<size_t>(j)] = a;
                                mvis_list.push_back(j);
                                mq.push_back(j);
                            }
                            if (has_h8 && cdPtr[a] <= 3u) {
                                static constexpr int32_t kDiag[4][2] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} };
                                for (const auto& d : kDiag) {
                                    const int32_t nx = x + d[0];
                                    const int32_t ny = y + d[1];
                                    if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                                    const int32_t j = ny * w + nx;
                                    if (is_open[static_cast<size_t>(j)] == 0u ||
                                        mouth_blocked[static_cast<size_t>(j)] != 0u ||
                                        mpar[static_cast<size_t>(j)] >= 0) continue;
                                    const int32_t f1 = y * w + nx;
                                    const int32_t f2 = ny * w + x;
                                    if (is_open[static_cast<size_t>(f1)] != 0u || is_open[static_cast<size_t>(f2)] != 0u) continue;
                                    if (mouth_blocked[static_cast<size_t>(f1)] != 0u || mouth_blocked[static_cast<size_t>(f2)] != 0u) continue;
                                    if (std::min(h8Ptr[f1], h8Ptr[f2]) > 128u) continue;
                                    if (dist[f1] == kUn && dist[f2] == kUn) continue;
                                    mpar[static_cast<size_t>(j)] = a;
                                    mvis_list.push_back(j);
                                    mq.push_back(j);
                                }
                            }
                        }

                        if (border_hit < 0) {
                            sealed_from_border = !cand_pins.empty();
                            final_enclosed_area = static_cast<uint64_t>(mvis_list.size());
                            break;
                        }
                        if (miter == kMaxOpenMouths) break;

                        // Reconstruct shortest path P[0..K-1] from seed_idx -> border_hit
                        std::vector<int32_t> path;
                        for (int32_t j = border_hit; ; j = mpar[static_cast<size_t>(j)]) {
                            path.push_back(j);
                            if (j == seed_idx || path.size() > 200000u) break;
                        }
                        if (path.size() < 4u || path.back() != seed_idx) break;
                        std::reverse(path.begin(), path.end());

                        auto eval_path_cut = [&](size_t idx, bool enforce_perp_flag) noexcept -> NarrowCutResult {
                            const size_t sk = 8u;
                            const int32_t pa = path[(idx >= sk) ? (idx - sk) : 0u];
                            const int32_t pb = path[std::min(idx + sk, path.size() - 1u)];
                            const double fdx = static_cast<double>((pb % w) - (pa % w));
                            const double fdy = static_cast<double>((pb / w) - (pa / w));
                            const int32_t p = path[idx];
                            return smart_fill_narrow_cut_open(
                                is_open.data(), w, h,
                                static_cast<double>(p % w) + 0.5, static_cast<double>(p / w) + 0.5,
                                mouth_max_ray, fdx, fdy, enforce_perp_flag, mouth_step, true
                            );
                        };

                        // Walk outward from seed_idx to find the FIRST breakout from 2-wall enclosure:
                        //   1) Open-sky breakout (no 2-wall cut <= mouth_max_len), OR
                        //   2) Sharp exterior flare-out (cut width suddenly jumps >= max(2.1x, +48px) within
                        //      16 path steps — catches real gaps even when surrounding art lies within 512px!).
                        struct SampledW {
                            size_t idx = 0u;
                            double len = 0.0;
                        };
                        std::vector<SampledW> recent_w;
                        recent_w.reserve(64);
                        size_t last_enclosed = 0u;
                        bool saw_enclosed = false;
                        bool saw_breakout = false;
                        bool flare_breakout = false;
                        const size_t stride = (path.size() > 160u) ? 2u : 1u;
                        for (size_t i = 0; i < path.size(); i += stride) {
                            const auto c_i = eval_path_cut(i, true);
                            const bool is_enc = c_i.valid && c_i.hit_wall_0 && c_i.hit_wall_1 && (c_i.len <= mouth_max_len);
                            if (is_enc) {
                                // Check for sharp local flare-out past a real lip into much wider exterior space
                                // (never trigger a fake lip right across a user-placed `Open` passage!)
                                bool jumped = false;
                                size_t lip_idx = 0u;
                                double lip_w = 1e9;
                                if (saw_enclosed && !recent_w.empty()) {
                                    for (size_t k = recent_w.size(); k > 0; ) {
                                        --k;
                                        const size_t dist_p = i - recent_w[k].idx;
                                        if (dist_p > 18u) break;
                                        if (has_ops && near_open[static_cast<size_t>(path[recent_w[k].idx])] != 0u) continue;
                                        if (dist_p >= 4u && recent_w[k].len <= 240.0) {
                                            const double w0 = recent_w[k].len;
                                            if (c_i.len >= std::max(w0 * 2.1, w0 + 48.0) && w0 < lip_w) {
                                                lip_w = w0;
                                                lip_idx = recent_w[k].idx;
                                                jumped = true;
                                            }
                                        }
                                    }
                                    if (jumped) {
                                        const size_t probe_i = std::min(i + 6u, path.size() - 1u);
                                        const auto c_p = eval_path_cut(probe_i, true);
                                        const bool stays_wide = !c_p.valid || !c_p.hit_wall_0 || !c_p.hit_wall_1 ||
                                            c_p.len >= std::max(lip_w * 1.9, lip_w + 40.0);
                                        if (stays_wide) {
                                            last_enclosed = lip_idx;
                                            saw_breakout = true;
                                            flare_breakout = true;
                                            break;
                                        }
                                    }
                                }
                                saw_enclosed = true;
                                last_enclosed = i;
                                recent_w.push_back(SampledW{ i, c_i.len });
                            } else if (saw_enclosed) {
                                // Confirm breakout wasn't just a 1-sample corner glitch
                                const size_t probe_i = std::min(i + 4u, path.size() - 1u);
                                const auto c_p = eval_path_cut(probe_i, true);
                                if (!c_p.valid || !c_p.hit_wall_0 || !c_p.hit_wall_1 || c_p.len > mouth_max_len) {
                                    saw_breakout = true;
                                    break;
                                }
                            }
                        }
                        if (!saw_enclosed || !saw_breakout) break;

                        // Refine exact exit pixel
                        size_t exact_exit = last_enclosed;
                        if (!flare_breakout) {
                            const size_t ref_hi = std::min(path.size() - 1u, last_enclosed + stride + 4u);
                            for (size_t i = last_enclosed; i <= ref_hi; ++i) {
                                const auto c_i = eval_path_cut(i, true);
                                if (c_i.valid && c_i.hit_wall_0 && c_i.hit_wall_1 && c_i.len <= mouth_max_len) {
                                    exact_exit = i;
                                }
                            }
                        } else {
                            // For sharp flare-out, snap to the exact narrowest throat in [last_enclosed .. last_enclosed + 6]
                            const size_t ref_hi = std::min(path.size() - 1u, last_enclosed + 6u);
                            double min_l = 1e9;
                            for (size_t i = last_enclosed; i <= ref_hi; ++i) {
                                const auto c_i = eval_path_cut(i, true);
                                if (c_i.valid && c_i.hit_wall_0 && c_i.hit_wall_1 && c_i.len < min_l) {
                                    min_l = c_i.len;
                                    exact_exit = i;
                                }
                            }
                        }
                        // Pick the narrowest 2-wall cut within a small window behind the exact exit ONLY if a genuine
                        // local pinch exists (e.g. wide gap on a ribbon > 4px narrower than the lip rounding),
                        // scanning backwards from `exact_exit` so parallel-walled tubes/sleeves & widening V-cones
                        // stay snapped right at the true wall endpoints!
                        const size_t win_lo = (exact_exit > 8u) ? (exact_exit - 8u) : 0u;
                        size_t best_idx = exact_exit;
                        NarrowCutResult cut = eval_path_cut(exact_exit, true);
                        for (size_t i = exact_exit; i > win_lo; ) {
                            --i;
                            const auto c_i = eval_path_cut(i, true);
                            if (c_i.valid && c_i.hit_wall_0 && c_i.hit_wall_1 && c_i.len <= mouth_max_len) {
                                if (!cut.valid || c_i.len < cut.len - 4.0) {
                                    cut = c_i;
                                    best_idx = i;
                                }
                            }
                        }
                        if (!cut.valid || !cut.hit_wall_0 || !cut.hit_wall_1 || cut.len > mouth_max_len) break;

                        const int32_t bp = path[best_idx];
                        const size_t sk = 8u;
                        const int32_t pa = path[(best_idx >= sk) ? (best_idx - sk) : 0u];
                        const int32_t pb = path[std::min(best_idx + sk, path.size() - 1u)];
                        const double sym_fx = static_cast<double>((pb % w) - (pa % w));
                        const double sym_fy = static_cast<double>((pb / w) - (pa / w));
                        // Prefer the outward escape vector past `best_idx` so sharp interior corners right before
                        // a wide gap (e.g. off-center click in a thin ribbon) align the dam across the true lips!
                        const int32_t p_out = path[std::min(best_idx + 12u, path.size() - 1u)];
                        const double out_fx = static_cast<double>((p_out % w) - (bp % w));
                        const double out_fy = static_cast<double>((p_out / w) - (bp / w));
                        const bool use_out_flow = (std::hypot(out_fx, out_fy) >= 4.0);
                        const double flow_x = use_out_flow ? out_fx : sym_fx;
                        const double flow_y = use_out_flow ? out_fy : sym_fy;
                        if (use_out_flow) {
                            const auto out_cut = smart_fill_narrow_cut_open(
                                is_open.data(), w, h,
                                static_cast<double>(bp % w) + 0.5, static_cast<double>(bp / w) + 0.5,
                                mouth_max_ray, flow_x, flow_y, true, 0.5, true, 0.45
                            );
                            if (out_cut.valid && out_cut.hit_wall_0 && out_cut.hit_wall_1 && out_cut.len <= mouth_max_len) {
                                cut = out_cut;
                            }
                        }

                        double mid_x = static_cast<double>(bp % w) + 0.5 + 0.5 * cut.ux * (cut.e1 - cut.e0);
                        double mid_y = static_cast<double>(bp / w) + 0.5 + 0.5 * cut.uy * (cut.e1 - cut.e0);
                        mid_x = std::clamp(mid_x, 0.5, static_cast<double>(w) - 0.5);
                        mid_y = std::clamp(mid_y, 0.5, static_cast<double>(h) - 0.5);
                        const int32_t rmx_i = std::clamp(static_cast<int32_t>(std::floor(mid_x)), 0, w - 1);
                        const int32_t rmy_i = std::clamp(static_cast<int32_t>(std::floor(mid_y)), 0, h - 1);
                        if (is_open[static_cast<size_t>(rmy_i) * static_cast<size_t>(w) + static_cast<size_t>(rmx_i)] != 0u) {
                            const auto refined = smart_fill_narrow_cut_open(
                                is_open.data(), w, h, mid_x, mid_y, mouth_max_ray, flow_x, flow_y, true, 0.5, true,
                                use_out_flow ? 0.45 : 0.72
                            );
                            if (refined.valid && refined.len <= cut.len + 1.0) {
                                cut = refined;
                                mid_x = std::clamp(mid_x + 0.5 * cut.ux * (cut.e1 - cut.e0), 0.5, static_cast<double>(w) - 0.5);
                                mid_y = std::clamp(mid_y + 0.5 * cut.uy * (cut.e1 - cut.e0), 0.5, static_cast<double>(h) - 0.5);
                            }
                        }

                        const double ax_l = mid_x - cut.ux * (cut.e0 + 1.5);
                        const double ay_l = mid_y - cut.uy * (cut.e0 + 1.5);
                        const double bx_l = mid_x + cut.ux * (cut.e1 + 1.5);
                        const double by_l = mid_y + cut.uy * (cut.e1 + 1.5);

                        // Stamp mouth dam in `mouth_blocked` so next iteration verifies enclosure or finds 2nd mouth!
                        const auto blk_cells = smart_fill_line_cells(ax_l, ay_l, bx_l, by_l, 2.0, 0, 0, w, h);
                        size_t newly_blocked = 0u;
                        for (const auto& c : blk_cells) {
                            const size_t ci = static_cast<size_t>(c.y) * static_cast<size_t>(w) + static_cast<size_t>(c.x);
                            if (mouth_blocked[ci] == 0u) { mouth_blocked[ci] = 1u; ++newly_blocked; }
                        }
                        if (newly_blocked == 0u) break;

                        const int32_t mid_xi = std::clamp(static_cast<int32_t>(std::floor(mid_x)), 0, w - 1);
                        const int32_t mid_yi = std::clamp(static_cast<int32_t>(std::floor(mid_y)), 0, h - 1);
                        const int32_t mid_idx = mid_yi * w + mid_xi;
                        if (has_ops && (near_open[bp] != 0u || near_open[mid_idx] != 0u)) {
                            continue;
                        }

                        double dx = -cut.uy;
                        double dy =  cut.ux;
                        if (dx * flow_x + dy * flow_y < 0.0) { dx = -dx; dy = -dy; }
                        const double ax_c = static_cast<double>(ox) + ax_l;
                        const double ay_c = static_cast<double>(oy) + ay_l;
                        const double bx_c = static_cast<double>(ox) + bx_l;
                        const double by_c = static_cast<double>(oy) + by_l;
                        const double cx_c = static_cast<double>(ox) + mid_x;
                        const double cy_c = static_cast<double>(oy) + mid_y;

                        SmartFillLeakPin pin{};
                        pin.x          = ox + mid_xi;
                        pin.y          = oy + mid_yi;
                        pin.cx         = cx_c;
                        pin.cy         = cy_c;
                        pin.has_center = true;
                        pin.width_px   = std::max(1, static_cast<int32_t>(std::lround(cut.len - 0.5)));
                        pin.bfs_dist   = (dist[mid_idx] != kUn) ? dist[mid_idx] : dist[bp];
                        pin.dir_x      = dx;
                        pin.dir_y      = dy;
                        pin.ax         = ax_c;
                        pin.ay         = ay_c;
                        pin.bx         = bx_c;
                        pin.by         = by_c;
                        pin.dam_cells  = smart_fill_centerline_dam_cells(
                            ax_c, ay_c, bx_c, by_c, dx, dy,
                            2.6, 1.0, ox, oy, ox + w, oy + h
                        );
                        pin.disc_cells = smart_fill_centerline_dam_cells(
                            ax_c, ay_c, bx_c, by_c, dx, dy,
                            4.5, 3.5, ox, oy, ox + w, oy + h
                        );
                        cand_pins.push_back(std::move(pin));
                    }

                    // Commit open-mouth pins ONLY if sealing them genuinely disconnected seed from canvas border
                    // and pulled back > 50% of the leaked fill!
                    if (sealed_from_border && final_enclosed_area >= 16ULL && final_enclosed_area * 2ULL < open_cnt) {
                        out.phase_used   |= 2u;
                        out.border_sealed = true;
                        for (auto& cp : cand_pins) {
                            bool dup = false;
                            for (const auto& ex : out.leak_pins) {
                                if (std::hypot(cp.center_x() - ex.center_x(), cp.center_y() - ex.center_y()) <= 6.0) {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup) out.leak_pins.push_back(std::move(cp));
                        }
                    }
                }
            }
        }
    }

    // 5. Blocked-pinch detector (iterates only pre-collected clear_d == 1 boundary + span flood!)
    if (find_pinches && trace.h8.size() >= n && n <= 4194304ULL && !bnd_pixels.empty()) {
        const uint8_t* h8 = trace.h8.data();
        const uint8_t* damPtr = has_ops ? near_dam.data() : nullptr;
        std::vector<int16_t> lab(n, int16_t{-1});
        int16_t* labPtr = lab.data();
        struct PocketInfo {
            int32_t area = 0;
            bool    border = false;
            int32_t min_d = 99;
            int32_t a = -1;
            int32_t b = -1;
            int32_t bnd_min_x = 0x7FFFFFFF;
            int32_t bnd_max_x = -0x7FFFFFFF;
            int32_t bnd_min_y = 0x7FFFFFFF;
            int32_t bnd_max_y = -0x7FFFFFFF;
            std::vector<int32_t> ds;
        };
        std::vector<PocketInfo> info;
        auto is_empty_unfilled = [&](size_t i) noexcept -> bool {
            return labPtr[i] < 0 && h8[i] < 128u && dist[i] == kUn && (!has_ops || !damPtr[i]);
        };
        auto flood_pocket = [&](int32_t sx0, int32_t sy0) -> int16_t {
            if (info.size() >= 32000u) return int16_t{-1};
            const int16_t id = static_cast<int16_t>(info.size());
            PocketInfo pi{};
            span_stack.clear();
            span_stack.push_back(SpanItem{sy0, sx0, sx0, -1, 0, -1});
            while (!span_stack.empty()) {
                const SpanItem sp = span_stack.back();
                span_stack.pop_back();
                const size_t ro = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                if (sp.y == 0 || sp.y == h - 1) pi.border = true;
                int32_t x = sp.x0;
                while (x <= sp.x1) {
                    if (!is_empty_unfilled(ro + static_cast<size_t>(x))) { ++x; continue; }
                    int32_t lx = x;
                    while (lx > 0 && is_empty_unfilled(ro + static_cast<size_t>(lx - 1))) --lx;
                    int32_t rx = x;
                    while (rx + 1 < w && is_empty_unfilled(ro + static_cast<size_t>(rx + 1))) ++rx;
                    if (lx == 0 || rx == w - 1) pi.border = true;
                    for (int32_t cx = lx; cx <= rx; ++cx) {
                        labPtr[ro + static_cast<size_t>(cx)] = id;
                    }
                    pi.area += (rx - lx + 1);
                    auto pushR = [&](int32_t ny) {
                        if (ny < 0 || ny >= h) return;
                        if (ny != sp.py || sp.prx < sp.plx) {
                            span_stack.push_back(SpanItem{ny, lx, rx, sp.y, lx, rx});
                        } else {
                            if (lx < sp.plx) span_stack.push_back(SpanItem{ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx});
                            if (rx > sp.prx) span_stack.push_back(SpanItem{ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx});
                        }
                    };
                    pushR(sp.y - 1);
                    pushR(sp.y + 1);
                    x = rx + 1;
                }
            }
            info.push_back(std::move(pi));
            return id;
        };

        constexpr int32_t kPinchRadius = 7;
        for (int32_t i : bnd_pixels) {
            const int32_t x = i % w;
            const int32_t y = i / w;
            int32_t l1 = -1, d1 = 99, b1 = -1;
            const int32_t yy0 = std::max(0, y - kPinchRadius);
            const int32_t yy1 = std::min(h - 1, y + kPinchRadius);
            const int32_t xx0 = std::max(0, x - kPinchRadius);
            const int32_t xx1 = std::min(w - 1, x + kPinchRadius);
            for (int32_t yy = yy0; yy <= yy1; ++yy) {
                const int32_t row_off = yy * w;
                for (int32_t xx = xx0; xx <= xx1; ++xx) {
                    const int32_t j = row_off + xx;
                    int32_t l = labPtr[j];
                    if (l < 0) {
                        if (!is_empty_unfilled(static_cast<size_t>(j))) continue;
                        l = flood_pocket(xx, yy);
                        if (l < 0) continue;
                    }
                    if (info[l].border || info[l].area < 20) continue;
                    const int32_t d = std::max(std::abs(xx - x), std::abs(yy - y));
                    if (d < d1) { d1 = d; l1 = l; b1 = j; }
                }
            }
            if (l1 < 0) continue;
            auto& f = info[l1];
            f.ds.push_back(d1);
            if (x < f.bnd_min_x) f.bnd_min_x = x;
            if (x > f.bnd_max_x) f.bnd_max_x = x;
            if (y < f.bnd_min_y) f.bnd_min_y = y;
            if (y > f.bnd_max_y) f.bnd_max_y = y;
            if (d1 < f.min_d) { f.min_d = d1; f.a = i; f.b = b1; }
        }

        constexpr size_t kMaxPinchPins = 8u;
        for (const auto& f : info) {
            if (out.pinch_pins.size() >= kMaxPinchPins) break;
            if (f.border || f.area < 20 || f.a < 0 || f.b < 0) continue;
            // Reject long shared outlines (even tapered/soft outlines whose minimum thickness
            // happens to dip locally): a genuine blocked pinch has compact total contact!
            if (f.ds.size() > 28u) continue;
            if ((f.bnd_max_x - f.bnd_min_x) > 18 || (f.bnd_max_y - f.bnd_min_y) > 18) continue;
            int32_t cnt = 0;
            for (int32_t d : f.ds) {
                if (d <= f.min_d + 1) ++cnt;
            }
            if (cnt > 12) continue;
            const int32_t ax_l = f.a % w, ay_l = f.a / w;
            const int32_t bx_l = f.b % w, by_l = f.b / w;
            const double mx_l = 0.5 * (static_cast<double>(ax_l) + static_cast<double>(bx_l));
            const double my_l = 0.5 * (static_cast<double>(ay_l) + static_cast<double>(by_l));
            const int32_t rmx = std::clamp(static_cast<int32_t>(std::lround(mx_l)), 0, w - 1);
            const int32_t rmy = std::clamp(static_cast<int32_t>(std::lround(my_l)), 0, h - 1);
            if (has_ops && near_dam[static_cast<size_t>(rmy) * w + rmx]) continue;
            const double ddx = static_cast<double>(bx_l - ax_l);
            const double ddy = static_cast<double>(by_l - ay_l);
            const double L = std::hypot(ddx, ddy);
            SmartFillPinchPin pp{};
            pp.x     = static_cast<double>(ox) + mx_l;
            pp.y     = static_cast<double>(oy) + my_l;
            pp.ax    = ox + ax_l;
            pp.ay    = oy + ay_l;
            pp.bx    = ox + bx_l;
            pp.by    = oy + by_l;
            pp.dir_x = (L > 1e-6) ? (ddx / L) : 1.0;
            pp.dir_y = (L > 1e-6) ? (ddy / L) : 0.0;
            out.pinch_pins.push_back(pp);
        }
    }

    return out;
}

// ============================================================================
// Pure Cached Tile Source for Live Retro-Active Re-Fills (< 5 ms!)
// Stores every reference & selection tile read during the initial fill so
// Close Off / Let Through / Flip / Ctrl+Z re-runs never touch live CSP layers!
// ============================================================================
class CachedSnapshotTileSource final : public sf::fill::smart::SmartTileSource {
public:
    CachedSnapshotTileSource() = default;

    void reset(int32_t width, int32_t height, bool has_sel) {
        w_ = width;
        h_ = height;
        has_sel_ = has_sel;
        truncated_ = false;
        input_tiles_.clear();
        empty_input_tiles_.clear();
        bound_tiles_.clear();
        overrides_.clear();
    }

    bool has_input_tile(int32_t tx, int32_t ty) const noexcept {
        const uint64_t k = pack_key(tx, ty);
        return input_tiles_.find(k) != input_tiles_.end() ||
               empty_input_tiles_.find(k) != empty_input_tiles_.end();
    }

    void put_empty_input_tile(int32_t tx, int32_t ty) {
        empty_input_tiles_.insert(pack_key(tx, ty));
    }

    void put_input_tile(int32_t tx, int32_t ty, sf::fill::smart::ImageRgba8 img) {
        const uint64_t k = pack_key(tx, ty);
        if (input_tiles_.find(k) != input_tiles_.end()) return;
        input_tiles_.emplace(k, std::move(img));
    }

    void put_bound_tile(int32_t tx, int32_t ty, std::vector<uint8_t> cov) {
        const uint64_t k = pack_key(tx, ty);
        if (bound_tiles_.find(k) != bound_tiles_.end()) return;
        bound_tiles_.emplace(k, std::move(cov));
    }

    void mark_truncated() noexcept { truncated_ = true; }
    bool truncated() const noexcept { return truncated_; }

    SmartFillOverrideGrid& overrides() noexcept { return overrides_; }
    const SmartFillOverrideGrid& overrides() const noexcept { return overrides_; }

    size_t cached_tile_count() const noexcept { return input_tiles_.size(); }

    std::int32_t width() const noexcept override { return w_; }
    std::int32_t height() const noexcept override { return h_; }

    sf::Result<sf::fill::smart::ImageRgba8> readInputTile(
        std::int32_t tx, std::int32_t ty, std::int32_t tileW, std::int32_t tileH
    ) override {
        const uint64_t k = pack_key(tx, ty);
        if (empty_input_tiles_.find(k) != empty_input_tiles_.end()) {
            sf::fill::smart::ImageRgba8 emptyImg;
            emptyImg.width = tileW;
            emptyImg.height = tileH;
            emptyImg.pixels.assign(static_cast<size_t>(tileW) * static_cast<size_t>(tileH),
                                   sf::fill::smart::Rgba8{ 0, 0, 0, 0 });
            return emptyImg;
        }
        auto it = input_tiles_.find(k);
        if (it != input_tiles_.end() && it->second.width == tileW && it->second.height == tileH) {
            return it->second;
        }
        // Fallback: stitch from cached 256x256 tiles if unaligned read (e.g. seed window)
        sf::fill::smart::ImageRgba8 img;
        img.width  = tileW;
        img.height = tileH;
        img.pixels.assign(static_cast<size_t>(tileW) * static_cast<size_t>(tileH),
                          sf::fill::smart::Rgba8{ 0, 0, 0, 0 });
        for (int32_t y = 0; y < tileH; ++y) {
            const int32_t gy = ty + y;
            const int32_t bty = (gy >> 8) << 8;
            for (int32_t x = 0; x < tileW; ++x) {
                const int32_t gx = tx + x;
                const int32_t btx = (gx >> 8) << 8;
                auto tit = input_tiles_.find(pack_key(btx, bty));
                if (tit != input_tiles_.end()) {
                    const int32_t lx = gx - btx;
                    const int32_t ly = gy - bty;
                    if (lx >= 0 && ly >= 0 && lx < tit->second.width && ly < tit->second.height) {
                        img.pixels[static_cast<size_t>(y) * tileW + x] =
                            tit->second.pixels[static_cast<size_t>(ly) * tit->second.width + lx];
                    }
                }
            }
        }
        return img;
    }

    sf::Result<std::optional<std::vector<std::uint8_t>>> readBoundTile(
        std::int32_t tx, std::int32_t ty, std::int32_t tileW, std::int32_t tileH
    ) override {
        if (!has_sel_) return std::optional<std::vector<std::uint8_t>>{ std::nullopt };
        auto it = bound_tiles_.find(pack_key(tx, ty));
        if (it != bound_tiles_.end() && it->second.size() == static_cast<size_t>(tileW) * static_cast<size_t>(tileH)) {
            return std::optional<std::vector<std::uint8_t>>{ it->second };
        }
        std::vector<uint8_t> cov(static_cast<size_t>(tileW) * static_cast<size_t>(tileH), 0u);
        return std::optional<std::vector<std::uint8_t>>{ std::move(cov) };
    }

    sf::Result<std::optional<std::vector<std::uint8_t>>> readOverrideTile(
        std::int32_t tx, std::int32_t ty, std::int32_t tileW, std::int32_t tileH
    ) override {
        return overrides_.read_tile(tx, ty, tileW, tileH);
    }

private:
    static uint64_t pack_key(int32_t tx, int32_t ty) noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(ty)) << 32) |
               static_cast<uint64_t>(static_cast<uint32_t>(tx));
    }

    int32_t w_ = 0;
    int32_t h_ = 0;
    bool    has_sel_ = false;
    bool    truncated_ = false;
    std::unordered_map<uint64_t, sf::fill::smart::ImageRgba8> input_tiles_;
    std::unordered_set<uint64_t>                               empty_input_tiles_;
    std::unordered_map<uint64_t, std::vector<uint8_t>>         bound_tiles_;
    SmartFillOverrideGrid                                      overrides_;
};

// ============================================================================
// Pure Session MRU Ring of Known Inks (Spec §4: <= 8 recent distinct Rgb8s)
// Automatically seeds Path C over opaque Paper so thin/colored lines stay crisp!
// ============================================================================
class SmartFillKnownInkRing {
public:
    static constexpr size_t kCap = 8u;

    SmartFillKnownInkRing() noexcept {
        // Always include pure black ink as baseline (Stage 1a commutative rim voting
        // rejects any color not actually present on the rim with 0 harm!)
        inks_[0] = sf::fill::smart::Rgb8{ 0, 0, 0 };
        count_ = 1u;
    }

    void record_color(uint8_t r, uint8_t g, uint8_t b) noexcept {
        // Skip near-white paper colors (luma > 242)
        if (r > 242u && g > 242u && b > 242u) return;
        const sf::fill::smart::Rgb8 c{ r, g, b };
        for (size_t i = 0; i < count_; ++i) {
            if (inks_[i].r == c.r && inks_[i].g == c.g && inks_[i].b == c.b) {
                // Move to front (MRU)
                for (size_t j = i; j > 0; --j) inks_[j] = inks_[j - 1];
                inks_[0] = c;
                return;
            }
        }
        const size_t shift_end = (count_ < kCap) ? count_ : (kCap - 1u);
        for (size_t j = shift_end; j > 0; --j) inks_[j] = inks_[j - 1];
        inks_[0] = c;
        if (count_ < kCap) ++count_;
    }

    size_t copy_to(sf::fill::smart::Rgb8 out[kCap]) const noexcept {
        for (size_t i = 0; i < count_; ++i) out[i] = inks_[i];
        return count_;
    }

private:
    sf::fill::smart::Rgb8 inks_[kCap]{};
    size_t count_ = 0u;
};

// ============================================================================
// Native GDI Overlay Painter for Live Smart Fill Pins, Dams, Openings & Drag
// Drawn inside ScreenBlitOffscreenToHDC clipped strictly to main canvas rect!
// ============================================================================
enum class SmartFillPinHitKind : uint8_t {
    None = 0,
    LeakPin = 1,
    ClosedDam = 2,
    PinchPin = 3,
    OpenedPinch = 4,
};

struct SmartFillPinHit {
    SmartFillPinHitKind kind = SmartFillPinHitKind::None;
    size_t index = 0u;
    double wx = 0.0;
    double wy = 0.0;
};

struct SmartFillOverlayTheme {
    COLORREF tooltip_bg     = RGB(42, 44, 50);
    COLORREF tooltip_border = RGB(96, 102, 114);
    COLORREF tooltip_text   = RGB(236, 238, 244);
    COLORREF accent         = RGB(94, 118, 160);
    bool     is_dark        = true;
};

// Pure, headless-testable state machine for click-and-drag multi-gap selection across gap buttons
struct SmartFillPinDragSelect {
    bool                active        = false;
    SmartFillPinHitKind mode          = SmartFillPinHitKind::None;
    bool                started_by_wt = false;
    bool                moved         = false;
    double              start_wx      = 0.0;
    double              start_wy      = 0.0;
    double              last_wx       = 0.0;
    double              last_wy       = 0.0;
    std::vector<size_t> selected;
    std::vector<std::pair<double, double>> trail_canvas;

    void reset() noexcept {
        active        = false;
        mode          = SmartFillPinHitKind::None;
        started_by_wt = false;
        moved         = false;
        start_wx      = 0.0;
        start_wy      = 0.0;
        last_wx       = 0.0;
        last_wy       = 0.0;
        selected.clear();
        trail_canvas.clear();
    }

    bool contains(size_t idx) const noexcept {
        for (size_t v : selected) {
            if (v == idx) return true;
        }
        return false;
    }

    bool add_unique(size_t idx) {
        if (contains(idx)) return false;
        selected.push_back(idx);
        return true;
    }

    void begin(const SmartFillPinHit& hit, double wx, double wy,
               const CanvasViewportTransform& xf, bool from_wintab = false) {
        reset();
        if (hit.kind == SmartFillPinHitKind::None) return;
        active        = true;
        mode          = hit.kind;
        started_by_wt = from_wintab;
        start_wx = last_wx = wx;
        start_wy = last_wy = wy;
        selected.push_back(hit.index);
        double cx = 0.0, cy = 0.0;
        if (xf.client_to_canvas(wx, wy, cx, cy)) {
            trail_canvas.emplace_back(cx, cy);
        }
    }
};

// Pure point hit-test against visible gap / dam / pinch buttons in client space
inline SmartFillPinHit smart_fill_hit_test_pins_pure(
    const CanvasViewportTransform& xf,
    const std::vector<SmartFillLeakPin>& leak_pins,
    const std::vector<SmartFillPinchPin>& pinch_pins,
    const std::vector<SmartFillVirtualOp>& ops,
    bool show_pinches,
    double wx, double wy, double radius_px
) noexcept {
    SmartFillPinHit best{};
    if (!xf.valid) return best;
    double best_d2 = radius_px * radius_px;
    auto check = [&](SmartFillPinHitKind k, size_t idx, double cx, double cy) {
        double px = 0.0, py = 0.0;
        if (!xf.canvas_to_client(cx, cy, px, py)) return;
        const double d2 = (px - wx) * (px - wx) + (py - wy) * (py - wy);
        if (d2 < best_d2) {
            best_d2 = d2;
            best = SmartFillPinHit{ k, idx, px, py };
        }
    };
    for (size_t i = 0; i < leak_pins.size(); ++i) {
        check(SmartFillPinHitKind::LeakPin, i, leak_pins[i].center_x(), leak_pins[i].center_y());
    }
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        check(op.kind == SmartFillOpKind::Dam ? SmartFillPinHitKind::ClosedDam : SmartFillPinHitKind::OpenedPinch,
              i, op.pin_x, op.pin_y);
    }
    if (show_pinches) {
        for (size_t i = 0; i < pinch_pins.size(); ++i) {
            check(SmartFillPinHitKind::PinchPin, i, pinch_pins[i].x + 0.5, pinch_pins[i].y + 0.5);
        }
    }
    return best;
}

// Sweeps a drag segment from (drag.last_wx, drag.last_wy) to (cur_wx, cur_wy) in client space,
// adding EVERY gap button matching `drag.mode` whose circle intersects the swept segment
// (ordered by sweep parameter `t`, deduplicated strictly once per drag gesture!).
inline size_t smart_fill_sweep_pins_along_segment(
    SmartFillPinDragSelect& drag,
    const CanvasViewportTransform& xf,
    const std::vector<SmartFillLeakPin>& leak_pins,
    const std::vector<SmartFillPinchPin>& pinch_pins,
    const std::vector<SmartFillVirtualOp>& ops,
    bool show_pinches,
    double cur_wx, double cur_wy,
    double hit_radius_px = 17.0
) {
    if (!drag.active || !xf.valid) return 0u;
    const double ax = drag.last_wx;
    const double ay = drag.last_wy;
    const double bx = cur_wx;
    const double by = cur_wy;
    if (std::hypot(bx - drag.start_wx, by - drag.start_wy) >= 4.0) {
        drag.moved = true;
    }

    const double r2 = hit_radius_px * hit_radius_px;
    std::vector<std::pair<double, size_t>> hits;
    auto test_one = [&](size_t idx, double cx, double cy) {
        if (drag.contains(idx)) return;
        double px = 0.0, py = 0.0;
        if (!xf.canvas_to_client(cx, cy, px, py)) return;
        double t = 0.0;
        if (smart_fill_point_to_seg_dist2(px, py, ax, ay, bx, by, &t) <= r2) {
            hits.emplace_back(t, idx);
        }
    };

    if (drag.mode == SmartFillPinHitKind::LeakPin) {
        for (size_t i = 0; i < leak_pins.size(); ++i) {
            test_one(i, leak_pins[i].center_x(), leak_pins[i].center_y());
        }
    } else if (drag.mode == SmartFillPinHitKind::ClosedDam || drag.mode == SmartFillPinHitKind::OpenedPinch) {
        const SmartFillOpKind want = (drag.mode == SmartFillPinHitKind::ClosedDam)
            ? SmartFillOpKind::Dam : SmartFillOpKind::Open;
        for (size_t i = 0; i < ops.size(); ++i) {
            if (ops[i].kind == want) test_one(i, ops[i].pin_x, ops[i].pin_y);
        }
    } else if (drag.mode == SmartFillPinHitKind::PinchPin && show_pinches) {
        for (size_t i = 0; i < pinch_pins.size(); ++i) {
            test_one(i, pinch_pins[i].x + 0.5, pinch_pins[i].y + 0.5);
        }
    }

    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
        return (a.first != b.first) ? (a.first < b.first) : (a.second < b.second);
    });
    size_t added = 0u;
    for (const auto& [t, idx] : hits) {
        (void)t;
        if (drag.add_unique(idx)) ++added;
    }

    if (std::hypot(bx - ax, by - ay) >= 2.5) {
        double cx = 0.0, cy = 0.0;
        if (xf.client_to_canvas(bx, by, cx, cy)) {
            if (drag.trail_canvas.size() < 256u) {
                drag.trail_canvas.emplace_back(cx, cy);
            } else {
                drag.trail_canvas.back() = { cx, cy };
            }
        }
    }
    drag.last_wx = bx;
    drag.last_wy = by;
    return added;
}

inline void draw_smart_fill_overlay_gdi(
    HDC hdc,
    const CanvasViewportTransform& xf,
    const std::vector<SmartFillLeakPin>& leak_pins,
    const std::vector<SmartFillPinchPin>& pinch_pins,
    const std::vector<SmartFillVirtualOp>& ops,
    const SmartFillPinHit& hovered,
    bool drag_active,
    SmartFillOpKind drag_kind,
    double drag_ax, double drag_ay,
    double drag_bx, double drag_by,
    uint64_t anim_start_ms,
    uint64_t now_ms,
    bool show_pinches = false,
    const SmartFillPinDragSelect* pin_drag = nullptr,
    const SmartFillOverlayTheme* theme = nullptr,
    const std::vector<SmartFillDamPt>* drag_polyline = nullptr   // live free-draw points; cursor is (drag_bx, drag_by)
) noexcept {
    if (!hdc || !xf.valid) return;
    const bool pin_drag_on = (pin_drag != nullptr && pin_drag->active);
    if (leak_pins.empty() && (!show_pinches || pinch_pins.empty()) && ops.empty() && !drag_active && !pin_drag_on) return;

    const SmartFillOverlayTheme def_theme{};
    const SmartFillOverlayTheme& th = theme ? *theme : def_theme;

    const int saved = SaveDC(hdc);
    IntersectClipRect(hdc, xf.clip_x0, xf.clip_y0, xf.clip_x1, xf.clip_y1);

    auto draw_ring = [&](double cx, double cy, int radius, COLORREF col, bool filled, int width_px) {
        double wx = 0.0, wy = 0.0;
        if (!xf.canvas_to_client(cx, cy, wx, wy)) return;
        const int ix = static_cast<int>(std::lround(wx));
        const int iy = static_cast<int>(std::lround(wy));
        if (ix + radius + 4 < xf.clip_x0 || ix - radius - 4 > xf.clip_x1 ||
            iy + radius + 4 < xf.clip_y0 || iy - radius - 4 > xf.clip_y1) return;

        // Subtle crisp dark/white contrast halo so quiet ring reads on both white paper & dark art
        HPEN halo_pen = CreatePen(PS_SOLID, width_px + 2, RGB(250, 250, 252));
        HGDIOBJ old_pen = SelectObject(hdc, halo_pen);
        HGDIOBJ old_br  = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Ellipse(hdc, ix - radius, iy - radius, ix + radius + 1, iy + radius + 1);
        SelectObject(hdc, old_pen);
        DeleteObject(halo_pen);

        HPEN ring_pen = CreatePen(PS_SOLID, width_px, col);
        HBRUSH fill_br = filled ? CreateSolidBrush(col) : nullptr;
        SelectObject(hdc, ring_pen);
        if (fill_br) SelectObject(hdc, fill_br);
        Ellipse(hdc, ix - radius, iy - radius, ix + radius + 1, iy + radius + 1);
        SelectObject(hdc, old_pen);
        SelectObject(hdc, old_br);
        DeleteObject(ring_pen);
        if (fill_br) DeleteObject(fill_br);
    };

    auto draw_check_mark = [&](double cx, double cy, COLORREF col) {
        double wx = 0.0, wy = 0.0;
        if (!xf.canvas_to_client(cx, cy, wx, wy)) return;
        const int ix = static_cast<int>(std::lround(wx));
        const int iy = static_cast<int>(std::lround(wy));
        HPEN cp = CreatePen(PS_SOLID, 2, col);
        HGDIOBJ old_p = SelectObject(hdc, cp);
        MoveToEx(hdc, ix - 4, iy, nullptr);
        LineTo(hdc, ix - 1, iy + 3);
        LineTo(hdc, ix + 5, iy - 3);
        SelectObject(hdc, old_p);
        DeleteObject(cp);
    };

    auto draw_seg = [&](double ax, double ay, double bx, double by, COLORREF col, int pen_style, int width_px) {
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        if (!xf.canvas_to_client(ax, ay, x0, y0) || !xf.canvas_to_client(bx, by, x1, y1)) return;
        HPEN halo = CreatePen(PS_SOLID, width_px + 2, RGB(248, 248, 250));
        HGDIOBJ old_p = SelectObject(hdc, halo);
        MoveToEx(hdc, static_cast<int>(std::lround(x0)), static_cast<int>(std::lround(y0)), nullptr);
        LineTo(hdc, static_cast<int>(std::lround(x1)), static_cast<int>(std::lround(y1)));
        SelectObject(hdc, old_p);
        DeleteObject(halo);

        HPEN p = CreatePen(pen_style, width_px, col);
        SelectObject(hdc, p);
        MoveToEx(hdc, static_cast<int>(std::lround(x0)), static_cast<int>(std::lround(y0)), nullptr);
        LineTo(hdc, static_cast<int>(std::lround(x1)), static_cast<int>(std::lround(y1)));
        SelectObject(hdc, old_p);
        DeleteObject(p);
    };

    // Free-draw dam stroke: same contrast halo and pen recipe as draw_seg, one Polyline call per pen.
    auto draw_polyline = [&](const SmartFillDamPt* cp, size_t n, const double* tail_xy,
                             COLORREF col, int pen_style, int width_px) {
        std::vector<POINT> pl;
        pl.reserve(n + 1u);
        auto push = [&](double cx, double cy) {
            double wx = 0.0, wy = 0.0;
            if (!xf.canvas_to_client(cx, cy, wx, wy)) return;
            const POINT p{ static_cast<LONG>(std::lround(wx)), static_cast<LONG>(std::lround(wy)) };
            if (pl.empty() || pl.back().x != p.x || pl.back().y != p.y) pl.push_back(p);   // collapse when zoomed out
        };
        for (size_t i = 0; i < n; ++i) push(cp[i].x, cp[i].y);
        if (tail_xy) push(tail_xy[0], tail_xy[1]);
        if (pl.size() < 2u) return;
        HPEN halo = CreatePen(PS_SOLID, width_px + 2, RGB(248, 248, 250));
        HGDIOBJ old_p = SelectObject(hdc, halo);
        Polyline(hdc, pl.data(), static_cast<int>(pl.size()));
        SelectObject(hdc, old_p);
        DeleteObject(halo);
        HPEN p = CreatePen(pen_style, width_px, col);
        SelectObject(hdc, p);
        Polyline(hdc, pl.data(), static_cast<int>(pl.size()));
        SelectObject(hdc, old_p);
        DeleteObject(p);
    };

    // 0. Multi-gap drag-select sweep trail (drawn beneath pins for clean readability)
    if (pin_drag_on && pin_drag->moved && pin_drag->trail_canvas.size() >= 2u) {
        const COLORREF trail_col =
            (pin_drag->mode == SmartFillPinHitKind::LeakPin)    ? RGB(245, 162, 38) :
            (pin_drag->mode == SmartFillPinHitKind::ClosedDam)  ? RGB(238, 86, 78)  :
                                                                  RGB(36, 206, 192);
        std::vector<POINT> pts;
        pts.reserve(pin_drag->trail_canvas.size());
        for (const auto& cp : pin_drag->trail_canvas) {
            double wx = 0.0, wy = 0.0;
            if (xf.canvas_to_client(cp.first, cp.second, wx, wy)) {
                pts.push_back(POINT{ static_cast<LONG>(std::lround(wx)), static_cast<LONG>(std::lround(wy)) });
            }
        }
        if (pts.size() >= 2u) {
            HPEN halo = CreatePen(PS_SOLID, 4, RGB(248, 248, 250));
            HGDIOBJ old_p = SelectObject(hdc, halo);
            Polyline(hdc, pts.data(), static_cast<int>(pts.size()));
            SelectObject(hdc, old_p);
            DeleteObject(halo);

            HPEN tp = CreatePen(PS_DOT, 2, trail_col);
            SelectObject(hdc, tp);
            Polyline(hdc, pts.data(), static_cast<int>(pts.size()));
            SelectObject(hdc, old_p);
            DeleteObject(tp);
        }
    }

    // 1. Placed virtual dams & openings
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        const bool is_dam = (op.kind == SmartFillOpKind::Dam);
        const bool is_sel = pin_drag_on &&
                            ((is_dam && pin_drag->mode == SmartFillPinHitKind::ClosedDam) ||
                             (!is_dam && pin_drag->mode == SmartFillPinHitKind::OpenedPinch)) &&
                            pin_drag->contains(i);
        const bool is_hov = (is_dam && hovered.kind == SmartFillPinHitKind::ClosedDam && hovered.index == i) ||
                            (!is_dam && hovered.kind == SmartFillPinHitKind::OpenedPinch && hovered.index == i);
        const COLORREF col = is_sel ? RGB(238, 86, 78) : (is_dam ? RGB(230, 148, 36) : RGB(36, 186, 174));
        const int op_style = is_sel ? PS_DASH : (is_dam ? PS_SOLID : PS_DOT);
        const int op_width = (is_hov || is_sel) ? 3 : 2;
        if (!op.polyline.empty()) {
            draw_polyline(op.polyline.data(), op.polyline.size(), nullptr, col, op_style, op_width);
        } else {
            draw_seg(op.ax, op.ay, op.bx, op.by, col, op_style, op_width);
        }
        draw_ring(op.pin_x, op.pin_y, (is_hov || is_sel) ? 10 : 7, col, is_dam && !is_sel, is_sel ? 3 : 2);
    }

    // 2. Active leaking gap quiet rings + subtle cut span (rock-steady static rings, zero pulse flicker)
    (void)anim_start_ms;
    (void)now_ms;
    for (size_t i = 0; i < leak_pins.size(); ++i) {
        const auto& p = leak_pins[i];
        const double pcx = p.center_x();
        const double pcy = p.center_y();
        const bool is_sel = pin_drag_on && pin_drag->mode == SmartFillPinHitKind::LeakPin && pin_drag->contains(i);
        const bool is_hov = (hovered.kind == SmartFillPinHitKind::LeakPin && hovered.index == i);
        const COLORREF col = is_sel ? RGB(240, 152, 38) : (is_hov ? RGB(255, 72, 64) : RGB(238, 86, 78));
        if (is_sel) {
            draw_seg(p.ax, p.ay, p.bx, p.by, RGB(245, 162, 38), PS_SOLID, 2);
        } else if (is_hov) {
            draw_seg(p.ax, p.ay, p.bx, p.by, RGB(255, 160, 48), PS_DASH, 2);
        } else if (p.ax != p.bx || p.ay != p.by) {
            double sx0 = 0.0, sy0 = 0.0, sx1 = 0.0, sy1 = 0.0;
            if (xf.canvas_to_client(p.ax, p.ay, sx0, sy0) &&
                xf.canvas_to_client(p.bx, p.by, sx1, sy1) &&
                std::hypot(sx1 - sx0, sy1 - sy0) >= 6.0) {
                draw_seg(p.ax, p.ay, p.bx, p.by, RGB(238, 110, 102), PS_DOT, 1);
            }
        }
        draw_ring(pcx, pcy, is_sel ? 11 : (is_hov ? 12 : 10), col, is_sel, (is_hov || is_sel) ? 3 : 2);
        if (is_sel) {
            draw_check_mark(pcx, pcy, RGB(255, 255, 255));
        }
    }

    // 3. Blocked pinch pins (Let Through targets — shown while Ctrl is held or during pinch drag)
    if (show_pinches || (pin_drag_on && pin_drag->mode == SmartFillPinHitKind::PinchPin)) {
        for (size_t i = 0; i < pinch_pins.size(); ++i) {
            const auto& p = pinch_pins[i];
            const bool is_sel = pin_drag_on && pin_drag->mode == SmartFillPinHitKind::PinchPin && pin_drag->contains(i);
            const bool is_hov = (hovered.kind == SmartFillPinHitKind::PinchPin && hovered.index == i);
            const COLORREF col = (is_hov || is_sel) ? RGB(32, 212, 198) : RGB(44, 178, 168);
            draw_ring(p.x + 0.5, p.y + 0.5, (is_hov || is_sel) ? 10 : 8, col, is_sel, is_sel ? 3 : 2);
            if (is_sel) {
                draw_check_mark(p.x + 0.5, p.y + 0.5, RGB(255, 255, 255));
            }
        }
    }

    // 4. Active Shift+drag (virtual dam) or Ctrl+drag (virtual opening) preview line
    if (drag_active) {
        const bool is_dam = (drag_kind == SmartFillOpKind::Dam);
        const COLORREF col = is_dam ? RGB(245, 162, 38) : RGB(36, 206, 192);
        if (is_dam && drag_polyline && !drag_polyline->empty()) {
            const double tail[2] = { drag_bx, drag_by };
            draw_polyline(drag_polyline->data(), drag_polyline->size(), tail, col, PS_SOLID, 3);
        } else {
            draw_seg(drag_ax, drag_ay, drag_bx, drag_by, col, is_dam ? PS_SOLID : PS_DASH, 3);
        }
    }

    // 5. Compact CSP-themed pill tooltip (active multi-gap drag count OR hovered pin info)
    wchar_t tip[128]{};
    double tip_anchor_x = hovered.wx;
    double tip_anchor_y = hovered.wy;
    if (pin_drag_on && (pin_drag->moved || pin_drag->selected.size() > 1u)) {
        tip_anchor_x = pin_drag->last_wx;
        tip_anchor_y = pin_drag->last_wy;
        const size_t cnt = pin_drag->selected.size();
        if (pin_drag->mode == SmartFillPinHitKind::LeakPin) {
            std::swprintf(tip, 128,
                cnt == 1u ? L"1 gap selected  \u00B7  Drag across more or release"
                          : L"%zu gaps selected  \u00B7  Release to close off", cnt);
        } else if (pin_drag->mode == SmartFillPinHitKind::ClosedDam) {
            std::swprintf(tip, 128,
                cnt == 1u ? L"1 dam selected  \u00B7  Drag across more or release"
                          : L"%zu dams selected  \u00B7  Release to reopen", cnt);
        } else if (pin_drag->mode == SmartFillPinHitKind::PinchPin) {
            std::swprintf(tip, 128, L"%zu pinch%ls selected  \u00B7  Release to let through",
                          cnt, cnt == 1u ? L"" : L"es");
        } else if (pin_drag->mode == SmartFillPinHitKind::OpenedPinch) {
            std::swprintf(tip, 128, L"%zu opening%ls selected  \u00B7  Release to block",
                          cnt, cnt == 1u ? L"" : L"s");
        }
    } else if (!pin_drag_on && hovered.kind != SmartFillPinHitKind::None) {
        if (hovered.kind == SmartFillPinHitKind::LeakPin && hovered.index < leak_pins.size()) {
            std::swprintf(tip, 128,
                leak_pins.size() > 1u
                    ? L"%d px gap  \u00B7  Click or drag across rings to close"
                    : L"%d px gap  \u00B7  Click to close off & unfill",
                leak_pins[hovered.index].width_px);
        } else if (hovered.kind == SmartFillPinHitKind::ClosedDam) {
            std::swprintf(tip, 128, L"Closed off  \u00B7  Click or drag to reopen");
        } else if (hovered.kind == SmartFillPinHitKind::PinchPin) {
            std::swprintf(tip, 128, L"Blocked pinch  \u00B7  Click or drag to let through");
        } else if (hovered.kind == SmartFillPinHitKind::OpenedPinch) {
            std::swprintf(tip, 128, L"Let through  \u00B7  Click or drag to block again");
        }
    }
    if (tip[0]) {
        HFONT fnt = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ old_f = SelectObject(hdc, fnt);
        SIZE sz{};
        const int tlen = static_cast<int>(std::wcslen(tip));
        GetTextExtentPoint32W(hdc, tip, tlen, &sz);
        int bx = static_cast<int>(std::lround(tip_anchor_x)) + 16;
        int by = static_cast<int>(std::lround(tip_anchor_y)) - (sz.cy + 10) / 2;
        const int bw = sz.cx + 16;
        const int bh = sz.cy + 8;
        if (bx + bw + 4 > xf.clip_x1) bx = static_cast<int>(std::lround(tip_anchor_x)) - bw - 16;
        if (by < xf.clip_y0 + 4) by = xf.clip_y0 + 4;
        if (by + bh + 4 > xf.clip_y1) by = xf.clip_y1 - bh - 4;
        HBRUSH bg = CreateSolidBrush(th.tooltip_bg);
        HPEN bd = CreatePen(PS_SOLID, 1, pin_drag_on ? th.accent : th.tooltip_border);
        HGDIOBJ old_b = SelectObject(hdc, bg);
        HGDIOBJ old_p = SelectObject(hdc, bd);
        RoundRect(hdc, bx, by, bx + bw, by + bh, 8, 8);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, th.tooltip_text);
        RECT tr{ bx + 8, by + 4, bx + bw - 8, by + bh - 4 };
        DrawTextW(hdc, tip, tlen, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
        SelectObject(hdc, old_b);
        SelectObject(hdc, old_p);
        SelectObject(hdc, old_f);
        DeleteObject(bg);
        DeleteObject(bd);
        DeleteObject(fnt);
    }

    RestoreDC(hdc, saved);
}

} // namespace csp_turbo
