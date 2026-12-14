#pragma once

// Engine 82 PR 4: projective homography math for XformKind::Homography (pure C++, zero D3D11, zero CSP).
//
//   x' = (m0 x + m1 y + m2) / (m6 x + m7 y + m8),  y' = (m3 x + m4 y + m5) / (m6 x + m7 y + m8)
//
// w-sign convention: for an EXACT inverse of a forward map whose source points all have w_f > 0,
// the inverse yields w_inv = 1 / w_f > 0 exactly on the visible image (H^-1 (H s / w_f) = s / w_f).
// Normalization therefore only ever divides by a POSITIVE scalar; a negative tile-origin w is carried
// in ResampleJobGpu::flags (kResampleFlagWNeg) instead of silently mirroring the visible half-plane.

#include "../composite_tile_cache.hpp" // LayerAffine2x3

#include <algorithm>
#include <cmath>

namespace csp_turbo::gp {

struct LayerHomography3x3 {
    double m[9] = { 1.0, 0.0, 0.0,  0.0, 1.0, 0.0,  0.0, 0.0, 1.0 };

    static LayerHomography3x3 identity() noexcept { return LayerHomography3x3{}; }

    static LayerHomography3x3 from_affine(const LayerAffine2x3& a) noexcept {
        LayerHomography3x3 h{};
        h.m[0] = a.a; h.m[1] = a.b; h.m[2] = a.tx;
        h.m[3] = a.c; h.m[4] = a.d; h.m[5] = a.ty;
        h.m[6] = 0.0; h.m[7] = 0.0; h.m[8] = 1.0;
        return h;
    }

    static LayerHomography3x3 scale_translate(double sx, double sy, double tx, double ty) noexcept {
        LayerHomography3x3 h{};
        h.m[0] = sx; h.m[4] = sy; h.m[2] = tx; h.m[5] = ty;
        return h;
    }

    bool finite() const noexcept {
        for (double v : m) if (!std::isfinite(v)) return false;
        return true;
    }

    // Affine iff the projective row is (0, 0, m8 != 0) up to a relative epsilon.
    bool is_affine(double rel_eps = 1e-12) const noexcept {
        if (!finite() || m[8] == 0.0) return false;
        const double s = std::abs(m[8]);
        return std::abs(m[6]) <= rel_eps * s && std::abs(m[7]) <= rel_eps * s;
    }

    LayerAffine2x3 to_affine() const noexcept {
        const double s = (m[8] != 0.0) ? 1.0 / m[8] : 0.0;
        return LayerAffine2x3{ m[0] * s, m[1] * s, m[2] * s, m[3] * s, m[4] * s, m[5] * s };
    }

    bool is_identity(double eps = 1e-9) const noexcept {
        return is_affine(eps) && to_affine().is_identity(eps);
    }

    // C = A * B  (apply B first, then A)
    static LayerHomography3x3 compose(const LayerHomography3x3& A, const LayerHomography3x3& B) noexcept {
        LayerHomography3x3 C{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                C.m[r * 3 + c] = A.m[r * 3 + 0] * B.m[c] + A.m[r * 3 + 1] * B.m[3 + c] + A.m[r * 3 + 2] * B.m[6 + c];
            }
        }
        return C;
    }

    double det() const noexcept {
        return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    }

    // Exact inverse (adjugate / det); keeps the w-sign convention. False when singular / non-finite.
    bool invert(LayerHomography3x3& out) const noexcept {
        if (!finite()) return false;
        const double d = det();
        double scale = 0.0;
        for (double v : m) scale = std::max(scale, std::abs(v));
        if (!std::isfinite(d) || scale == 0.0 || std::abs(d) <= 1e-12 * scale * scale * scale) return false;
        const double id = 1.0 / d;
        LayerHomography3x3 r{};
        r.m[0] =  (m[4] * m[8] - m[5] * m[7]) * id;
        r.m[1] = -(m[1] * m[8] - m[2] * m[7]) * id;
        r.m[2] =  (m[1] * m[5] - m[2] * m[4]) * id;
        r.m[3] = -(m[3] * m[8] - m[5] * m[6]) * id;
        r.m[4] =  (m[0] * m[8] - m[2] * m[6]) * id;
        r.m[5] = -(m[0] * m[5] - m[2] * m[3]) * id;
        r.m[6] =  (m[3] * m[7] - m[4] * m[6]) * id;
        r.m[7] = -(m[0] * m[7] - m[1] * m[6]) * id;
        r.m[8] =  (m[0] * m[4] - m[1] * m[3]) * id;
        if (!r.finite()) return false;
        out = r;
        return true;
    }

    double w_at(double x, double y) const noexcept { return m[6] * x + m[7] * y + m[8]; }

    // Maps (x, y). Returns false when w <= eps (at / past the horizon); out_x / out_y untouched then.
    bool map_point(double x, double y, double& out_x, double& out_y, double& out_w, double eps = 1e-12) const noexcept {
        const double w = w_at(x, y);
        out_w = w;
        if (!(w > eps)) return false;
        const double ox = (m[0] * x + m[1] * y + m[2]) / w;
        const double oy = (m[3] * x + m[4] * y + m[5]) / w;
        if (!std::isfinite(ox) || !std::isfinite(oy)) return false;
        out_x = ox;
        out_y = oy;
        return true;
    }

    // Largest source step per output pixel at (x, y) (Jacobian column norms) for source LOD selection.
    // P2-15: evaluated once per layer at the footprint center (mild aliasing under extreme foreshortening).
    double jacobian_step(double x, double y) const noexcept {
        const double w = w_at(x, y);
        if (!(std::abs(w) > 1e-300)) return 0.0;
        const double u = m[0] * x + m[1] * y + m[2];
        const double v = m[3] * x + m[4] * y + m[5];
        const double iw2 = 1.0 / (w * w);
        const double dux = (m[0] * w - u * m[6]) * iw2, duy = (m[1] * w - u * m[7]) * iw2;
        const double dvx = (m[3] * w - v * m[6]) * iw2, dvy = (m[4] * w - v * m[7]) * iw2;
        const double s = std::max(std::hypot(dux, dvx), std::hypot(duy, dvy));
        return std::isfinite(s) ? s : 0.0;
    }

    // Unit square -> quad (Heckbert 1989): (0,0)->p0, (1,0)->p1, (1,1)->p2, (0,1)->p3.
    static bool square_to_quad(const double px[4], const double py[4], LayerHomography3x3& out) noexcept {
        const double sx = px[0] - px[1] + px[2] - px[3];
        const double sy = py[0] - py[1] + py[2] - py[3];
        LayerHomography3x3 h{};
        if (sx == 0.0 && sy == 0.0) {
            h.m[0] = px[1] - px[0]; h.m[1] = px[2] - px[1]; h.m[2] = px[0];
            h.m[3] = py[1] - py[0]; h.m[4] = py[2] - py[1]; h.m[5] = py[0];
        } else {
            const double dx1 = px[1] - px[2], dx2 = px[3] - px[2];
            const double dy1 = py[1] - py[2], dy2 = py[3] - py[2];
            const double den = dx1 * dy2 - dx2 * dy1;
            if (!std::isfinite(den) || den == 0.0) return false;
            const double g  = (sx * dy2 - dx2 * sy) / den;
            const double hh = (dx1 * sy - sx * dy1) / den;
            h.m[0] = px[1] - px[0] + g * px[1]; h.m[1] = px[3] - px[0] + hh * px[3]; h.m[2] = px[0];
            h.m[3] = py[1] - py[0] + g * py[1]; h.m[4] = py[3] - py[0] + hh * py[3]; h.m[5] = py[0];
            h.m[6] = g; h.m[7] = hh; h.m[8] = 1.0;
        }
        if (!h.finite()) return false;
        out = h;
        return true;
    }

    // Source rect [x0,x1] x [y0,y1] -> quad p0..p3 (TL, TR, BR, BL). Rejects folded / non-convex quads
    // (a source corner with w <= 0 would put part of the image behind the horizon).
    static bool rect_to_quad(double x0, double y0, double x1, double y1, const double px[4], const double py[4],
                             LayerHomography3x3& out) noexcept {
        if (!(x1 > x0) || !(y1 > y0)) return false;
        LayerHomography3x3 sq{};
        if (!square_to_quad(px, py, sq)) return false;
        const double iw = 1.0 / (x1 - x0), ih = 1.0 / (y1 - y0);
        const LayerHomography3x3 h = compose(sq, scale_translate(iw, ih, -x0 * iw, -y0 * ih));
        const double cx[4] = { x0, x1, x1, x0 }, cy[4] = { y0, y0, y1, y1 };
        for (int i = 0; i < 4; ++i) if (!(h.w_at(cx[i], cy[i]) > 0.0)) return false;
        // Convexity: consecutive edge cross products share one sign.
        double sgn = 0.0;
        for (int i = 0; i < 4; ++i) {
            const int j = (i + 1) & 3, k = (i + 2) & 3;
            const double cr = (px[j] - px[i]) * (py[k] - py[j]) - (py[j] - py[i]) * (px[k] - px[j]);
            if (!(std::abs(cr) > 0.0)) return false;
            if (sgn == 0.0) sgn = cr; else if ((cr > 0.0) != (sgn > 0.0)) return false;
        }
        out = h;
        return true;
    }
};

// ----------------------------------------------------------------------------
// CSP 5.2.1.0 PWResizableImageInfo mode 2 ("free transform", projective) decode (verified read-only):
//   per-tile dispatch 0x1425702F0: mode 2 && [xf+0xC0] != 0 -> 0x142570750 -> 0x14270FAE0 (homography warp);
//   mode 3 && [xf+0xC0] != 0 -> 0x1426B8300 (quadratic B-spline grid warp: NOT projective -> RenderCache);
//   mode 2/3 && [xf+0xC0] == 0 -> affine path 0x142571A20.
//   dst grid: cols [xf+0x1C], rows [xf+0x20], points [xf+0x28, xf+0x30) (24-byte elements, x/y doubles);
//             mode 2 is a 2x2 grid [0]=TL [1]=TR [2]=BL [3]=BR (renderer walks TL, TR, BR, BL).
//   src quad: [xf+0x260], [+0x270], [+0x280], [+0x290] (x/y doubles) = TL, TR, BR, BL.
//   0x1426B4960 solves the 8x8 DLT dst -> src (inverse map, h8 = 1); both quads must be strictly convex with
//   consistent winding (0x1426B47F0) or the tile renders nothing. Core affine fields (+0x40..+0x78, +0x2B0) are
//   NOT read by the projective rasterizer: the corners are final.
//   filter: [xf+0x90] != 0 ? [xf+0x80] : nearest -> 1/other = nearest, 0/3 = bilinear, 2/4 = Keys a=-1 bicubic
//   (0x14346B5E0), 5 = area average. Pixel centers: bicubic/bilinear shift dst and src by -0.5, nearest shifts
//   dst only, which is exactly ResampleCS (dx = px + 0.5; bicubic samples at fx - 0.5; nearest floor(fx)).
// ----------------------------------------------------------------------------
enum class KfResampleFilter : uint8_t { Nearest = 0u, Bicubic = 1u, Unsupported = 2u };

constexpr KfResampleFilter kf_resample_filter(int32_t filt_80, int32_t filt_on_90) noexcept {
    if (filt_on_90 == 0) return KfResampleFilter::Nearest;
    switch (filt_80) {
        case 2: case 4: return KfResampleFilter::Bicubic;
        case 0: case 3: case 5: return KfResampleFilter::Unsupported; // bilinear / area average: CSP RenderCache
        default: return KfResampleFilter::Nearest;
    }
}

// Strictly convex, consistently wound quad (CSP 0x1426B47F0 semantics).
inline bool quad_strictly_convex(const double px[4], const double py[4]) noexcept {
    double sgn = 0.0;
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(px[i]) || !std::isfinite(py[i])) return false;
        const int j = (i + 1) & 3, k = (i + 2) & 3;
        const double cr = (px[j] - px[i]) * (py[k] - py[j]) - (py[j] - py[i]) * (px[k] - px[j]);
        if (!(std::abs(cr) > 0.0)) return false;
        if (sgn == 0.0) sgn = cr; else if ((cr > 0.0) != (sgn > 0.0)) return false;
    }
    return true;
}

// Forward map source quad -> destination quad (both TL, TR, BR, BL), normalized to m8 = 1 with w > 0 on the
// source quad. False when either quad is not strictly convex or the map is singular.
inline bool homography_from_quads(const double sx[4], const double sy[4], const double dx[4], const double dy[4],
                                  LayerHomography3x3& out) noexcept;

// Per-tile normalized inverse job coefficients (what ResampleJobGpu carries as floats).
struct HomographyTileJob {
    double   c[8]  = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0 }; // inv_m0..inv_m7 (inv_m8 == 1)
    bool     w_neg = false;  // the tile-origin w was negative (kResampleFlagWNeg)
    uint8_t  corners_front = 0u; // how many of the 4 tile corners have w > 0 (0 = fully past the horizon)
};

// Normalizes a dst-tile-local inverse homography so inv_m8 == 1 while preserving the visible half-plane.
// Returns false only when the tile origin sits exactly on the horizon AND no finite rescale exists.
inline bool normalize_tile_homography(const LayerHomography3x3& tile_inv, HomographyTileJob& out) noexcept {
    double m8 = tile_inv.m[8];
    if (!std::isfinite(m8)) return false;
    if (m8 == 0.0) {
        // Horizon passes exactly through the tile's (0, 0) pixel corner (never a sample center): nudge the
        // normalizer by a negligible amount carrying the sign of w at the tile center.
        const double wc = tile_inv.w_at(128.0, 128.0);
        m8 = (wc >= 0.0 ? 1.0 : -1.0) * 1e-9 * std::max(1.0, std::abs(tile_inv.m[6]) + std::abs(tile_inv.m[7]));
    }
    const double s = 1.0 / m8;
    for (int i = 0; i < 8; ++i) {
        out.c[i] = tile_inv.m[i] * s;
        if (!std::isfinite(out.c[i]) || std::abs(out.c[i]) > 3.0e38) return false;
    }
    out.w_neg = (m8 < 0.0);
    const double cx[4] = { 0.0, 256.0, 0.0, 256.0 }, cy[4] = { 0.0, 0.0, 256.0, 256.0 };
    out.corners_front = 0u;
    for (int i = 0; i < 4; ++i) if (tile_inv.w_at(cx[i], cy[i]) > 0.0) ++out.corners_front;
    return true;
}

inline bool homography_from_quads(const double sx[4], const double sy[4], const double dx[4], const double dy[4],
                                  LayerHomography3x3& out) noexcept {
    if (!quad_strictly_convex(sx, sy) || !quad_strictly_convex(dx, dy)) return false;
    LayerHomography3x3 hs{}, hd{}, hs_inv{};
    if (!LayerHomography3x3::square_to_quad(sx, sy, hs) || !LayerHomography3x3::square_to_quad(dx, dy, hd)) return false;
    if (!hs.invert(hs_inv)) return false;
    LayerHomography3x3 h = LayerHomography3x3::compose(hd, hs_inv);
    // Orient so w > 0 inside the source quad (an overall sign flip is the same projective map).
    const double cx = 0.25 * (sx[0] + sx[1] + sx[2] + sx[3]), cy = 0.25 * (sy[0] + sy[1] + sy[2] + sy[3]);
    const double wc = h.w_at(cx, cy);
    if (!std::isfinite(wc) || wc == 0.0) return false;
    const double s = 1.0 / wc; // positive normalizer after orienting; keeps every in-quad w > 0
    for (double& v : h.m) v *= s;
    if (!(h.m[8] != 0.0) || !h.finite()) return false;
    for (int i = 0; i < 4; ++i) if (!(h.w_at(sx[i], sy[i]) > 0.0)) return false;
    LayerHomography3x3 probe{};
    if (!h.invert(probe)) return false;
    out = h;
    return true;
}

} // namespace csp_turbo::gp
