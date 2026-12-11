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
    bool    valid      = false;
    int32_t origin_x   = 0;
    int32_t origin_y   = 0;
    int32_t clip_x0    = 0;
    int32_t clip_y0    = 0;
    int32_t clip_x1    = 0;
    int32_t clip_y1    = 0;
    double  matrix6[6] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 }; // view -> mip_lvl
    double  mip_scale  = 1.0;                              // double(1 << mip_lvl)
    double  zoom_scale = 1.0;
    uint64_t stamp_ms  = 0ULL;

    bool client_to_canvas(double wx, double wy, double& out_cx, double& out_cy) const noexcept {
        if (!valid) return false;
        const double vx = wx - static_cast<double>(origin_x);
        const double vy = wy - static_cast<double>(origin_y);
        out_cx = (matrix6[0] * vx + matrix6[1] * vy + matrix6[2]) * mip_scale;
        out_cy = (matrix6[3] * vx + matrix6[4] * vy + matrix6[5]) * mip_scale;
        return std::isfinite(out_cx) && std::isfinite(out_cy);
    }

    bool canvas_to_client(double cx, double cy, double& out_wx, double& out_wy) const noexcept {
        if (!valid || mip_scale <= 0.0) return false;
        const double inv_ms = 1.0 / mip_scale;
        const double ux = cx * inv_ms - matrix6[2];
        const double uy = cy * inv_ms - matrix6[5];
        const double det = matrix6[0] * matrix6[4] - matrix6[1] * matrix6[3];
        if (std::fabs(det) < 1e-12) return false;
        const double vx = ( matrix6[4] * ux - matrix6[1] * uy) / det;
        const double vy = (-matrix6[3] * ux + matrix6[0] * uy) / det;
        out_wx = vx + static_cast<double>(origin_x);
        out_wy = vy + static_cast<double>(origin_y);
        return std::isfinite(out_wx) && std::isfinite(out_wy);
    }

    bool point_in_canvas_clip(int32_t wx, int32_t wy) const noexcept {
        return valid && wx >= clip_x0 && wx < clip_x1 && wy >= clip_y0 && wy < clip_y1;
    }
};

struct SmartFillPixelCoord {
    int32_t x = 0;
    int32_t y = 0;
};

struct SmartFillLeakPin {
    int32_t x = 0;          // Canvas coordinates
    int32_t y = 0;
    int32_t width_px = 1;   // Shortest cut width across the escaping gap
    uint32_t bfs_dist = 0;  // Arrival BFS step
    double dir_x = 1.0;     // Direction of flow through gap
    double dir_y = 0.0;
    double ax = 0.0, ay = 0.0; // Dam endpoints across the gap (canvas coords)
    double bx = 0.0, by = 0.0;
    std::vector<SmartFillPixelCoord> dam_cells;
    std::vector<SmartFillPixelCoord> disc_cells;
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

struct SmartFillVirtualOp {
    SmartFillOpKind kind = SmartFillOpKind::Dam;
    double ax = 0.0, ay = 0.0;
    double bx = 0.0, by = 0.0;
    double pin_x = 0.0, pin_y = 0.0;
    double dir_x = 1.0, dir_y = 0.0;
    std::vector<SmartFillPixelCoord> cells;
};

struct SmartFillHistSnap {
    std::vector<SmartFillVirtualOp> ops;
    int32_t seed_x = 0;
    int32_t seed_y = 0;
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

// Sparse tile-backed virtual barrier/opening map (0=untouched, 1=dam, 2=open)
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
            const uint8_t v = (op.kind == SmartFillOpKind::Dam) ? 1u : 2u;
            for (const auto& c : op.cells) {
                const int32_t lx = c.x - bounds_x;
                const int32_t ly = c.y - bounds_y;
                if (lx < 0 || ly < 0) continue;
                set_local(lx, ly, v);
            }
        }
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
    uint64_t                       filled_pixels = 0ULL;
};

struct NarrowCutResult {
    double len = 99.0;
    double ux  = 1.0;
    double uy  = 0.0;
    double e0  = 1.0;
    double e1  = 1.0;
};

inline NarrowCutResult smart_fill_narrow_cut(
    const uint32_t* dist, int32_t w, int32_t h, double cx, double cy
) noexcept {
    constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
    constexpr double kPi = 3.14159265358979323846;
    NarrowCutResult best{};
    best.len = 1e9;
    for (int a = 0; a < 16; ++a) {
        const double th = static_cast<double>(a) * (kPi / 16.0);
        const double ux = std::cos(th);
        const double uy = std::sin(th);
        auto run = [&](double sg) noexcept -> double {
            double q = 0.5;
            for (; q <= 18.0; q += 0.5) {
                const int32_t xx = static_cast<int32_t>(std::floor(cx + ux * q * sg));
                const int32_t yy = static_cast<int32_t>(std::floor(cy + uy * q * sg));
                if (xx < 0 || yy < 0 || xx >= w || yy >= h || dist[static_cast<size_t>(yy) * w + xx] == kUn) {
                    break;
                }
            }
            return q;
        };
        const double e0 = run(-1.0);
        const double e1 = run(1.0);
        const double len = e0 + e1;
        if (len < best.len) {
            best = NarrowCutResult{ len, ux, uy, e0, e1 };
        }
    }
    return best;
}

inline SmartFillAnalysisResult analyze_smart_fill_bottlenecks(
    const sf::fill::smart::SmartFillTrace& trace,
    int32_t bounds_x,
    int32_t bounds_y,
    const std::vector<SmartFillVirtualOp>& active_ops,
    bool find_pinches = true,
    int32_t r_core = 4,
    int32_t room_min_px = 64
) {
    SmartFillAnalysisResult out;
    const int32_t w = trace.width;
    const int32_t h = trace.height;
    if (w <= 0 || h <= 0) return out;
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (trace.bfsDist.size() < n) return out;
    // Safety cap on absurdly huge canvases (> 16M px active box)
    if (n > 16777216ULL) return out;

    constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
    const uint32_t* dist = trace.bfsDist.data();
    const int32_t ox = bounds_x + trace.originX;
    const int32_t oy = bounds_y + trace.originY;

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
            for (int32_t yy = y0; yy <= y1; ++yy) {
                std::memset(m.data() + static_cast<size_t>(yy) * w + x0, 1, static_cast<size_t>(x1 - x0 + 1));
            }
        };
        for (const auto& op : active_ops) {
            for (const auto& c : op.cells) {
                const int32_t lx = c.x - ox;
                const int32_t ly = c.y - oy;
                if (lx < -8 || ly < -8 || lx >= w + 8 || ly >= h + 8) continue;
                if (op.kind == SmartFillOpKind::Open) stamp_mask(near_open, lx, ly, 5);
                else                                  stamp_mask(near_dam,  lx, ly, 7);
            }
        }
    }

    // 1 & 2. Single-pass filled count + AVX2 separable uint8 Chebyshev clearance transform
    //        capped at kMaxCap = min(r_core + 1, 250) + inline collection of clear_d == 1 boundary!
    const int32_t kMaxCap = std::clamp(r_core + 1, 1, 250);
    const uint8_t cap8 = static_cast<uint8_t>(kMaxCap);
    const int32_t rad = kMaxCap - 1;
    std::vector<uint8_t> clear_d(n, 0u);
    std::vector<int32_t> bnd_pixels;
    bnd_pixels.reserve(std::min<size_t>(n, 16384u));

    uint64_t filled_cnt = 0;
    {
        const size_t padW = static_cast<size_t>(w) + static_cast<size_t>(2 * rad);
        std::vector<uint8_t> rowF(padW, cap8);
        const int32_t ringRows = 2 * rad + 1;
        std::vector<std::vector<uint8_t>> dHRing(static_cast<size_t>(ringRows), std::vector<uint8_t>(static_cast<size_t>(w), cap8));
        std::vector<uint8_t> constCapRow(static_cast<size_t>(w), cap8);

        auto buildRowDH = [&](int32_t ry, std::vector<uint8_t>& outDH) {
            if (ry < 0 || ry >= h) {
                std::memset(outDH.data(), cap8, static_cast<size_t>(w));
                return;
            }
            const uint32_t* dRow = dist + static_cast<size_t>(ry) * static_cast<size_t>(w);
            uint8_t* fPtr = rowF.data() + rad;
            int32_t x = 0;
#if defined(__AVX2__)
            const __m256i vUn = _mm256_set1_epi32(-1);
            const __m256i vCap8 = _mm256_set1_epi8(static_cast<char>(cap8));
            const __m256i shuf = _mm256_setr_epi8(
                0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
            for (; x + 32 <= w; x += 32) {
                const __m256i m0 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(dRow + x)), vUn);
                const __m256i m1 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(dRow + x + 8)), vUn);
                const __m256i m2 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(dRow + x + 16)), vUn);
                const __m256i m3 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(dRow + x + 24)), vUn);
                const __m256i lo01 = _mm256_unpacklo_epi32(_mm256_shuffle_epi8(m0, shuf), _mm256_shuffle_epi8(m1, shuf));
                const __m256i lo23 = _mm256_unpacklo_epi32(_mm256_shuffle_epi8(m2, shuf), _mm256_shuffle_epi8(m3, shuf));
                const __m128i p0 = _mm_unpacklo_epi32(_mm256_castsi256_si128(lo01), _mm256_extracti128_si256(lo01, 1));
                const __m128i p1 = _mm_unpacklo_epi32(_mm256_castsi256_si128(lo23), _mm256_extracti128_si256(lo23, 1));
                const __m256i isUn = _mm256_set_m128i(p1, p0);
                const __m256i fVec = _mm256_andnot_si256(isUn, vCap8);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(fPtr + x), fVec);
                const uint32_t unMask = static_cast<uint32_t>(_mm256_movemask_epi8(isUn));
                filled_cnt += static_cast<uint64_t>(32 - std::popcount(unMask));
            }
#endif
            for (; x < w; ++x) {
                if (dRow[x] != kUn) {
                    fPtr[x] = cap8;
                    ++filled_cnt;
                } else {
                    fPtr[x] = 0u;
                }
            }
            // Horizontal Chebyshev DT capped at cap8: outDH[x] = min_{k=-rad..rad} max(|k|, rowF[x+k])
            uint8_t* dst = outDH.data();
            x = 0;
#if defined(__AVX2__)
            for (; x + 32 <= w; x += 32) {
                __m256i best = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fPtr + x));
                for (int32_t k = 1; k <= rad; ++k) {
                    const __m256i vk = _mm256_set1_epi8(static_cast<char>(k));
                    const __m256i vl = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fPtr + x - k));
                    const __m256i vr = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fPtr + x + k));
                    best = _mm256_min_epu8(best, _mm256_max_epu8(_mm256_min_epu8(vl, vr), vk));
                }
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), best);
            }
#endif
            for (; x < w; ++x) {
                uint8_t b = fPtr[x];
                for (int32_t k = 1; k <= rad; ++k) {
                    const uint8_t m = std::min(fPtr[x - k], fPtr[x + k]);
                    const uint8_t cand = m > static_cast<uint8_t>(k) ? m : static_cast<uint8_t>(k);
                    if (cand < b) b = cand;
                }
                dst[x] = b;
            }
        };

        for (int32_t ry = 0; ry <= std::min(rad, h - 1); ++ry) {
            buildRowDH(ry, dHRing[static_cast<size_t>(ry % ringRows)]);
        }
        for (int32_t y = 0; y < h; ++y) {
            if (y + rad < h && y > 0) {
                buildRowDH(y + rad, dHRing[static_cast<size_t>((y + rad) % ringRows)]);
            }
            const uint8_t* c0 = dHRing[static_cast<size_t>(y % ringRows)].data();
            const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(w);
            uint8_t* outRow = clear_d.data() + rowOff;
            int32_t x = 0;
#if defined(__AVX2__)
            const __m256i vOne = _mm256_set1_epi8(1);
            for (; x + 32 <= w; x += 32) {
                __m256i best = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(c0 + x));
                for (int32_t k = 1; k <= rad; ++k) {
                    const __m256i vk = _mm256_set1_epi8(static_cast<char>(k));
                    const uint8_t* rUp = (y - k >= 0) ? dHRing[static_cast<size_t>((y - k) % ringRows)].data() : constCapRow.data();
                    const uint8_t* rDn = (y + k < h)  ? dHRing[static_cast<size_t>((y + k) % ringRows)].data() : constCapRow.data();
                    const __m256i vu = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rUp + x));
                    const __m256i vd = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rDn + x));
                    best = _mm256_min_epu8(best, _mm256_max_epu8(_mm256_min_epu8(vu, vd), vk));
                }
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(outRow + x), best);
                uint32_t m1 = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(best, vOne)));
                while (m1 != 0u) {
                    const int32_t bit = static_cast<int32_t>(std::countr_zero(m1));
                    bnd_pixels.push_back(static_cast<int32_t>(rowOff) + x + bit);
                    m1 &= m1 - 1u;
                }
            }
#endif
            for (; x < w; ++x) {
                uint8_t b = c0[x];
                for (int32_t k = 1; k <= rad; ++k) {
                    const uint8_t vu = (y - k >= 0) ? dHRing[static_cast<size_t>((y - k) % ringRows)][static_cast<size_t>(x)] : cap8;
                    const uint8_t vd = (y + k < h)  ? dHRing[static_cast<size_t>((y + k) % ringRows)][static_cast<size_t>(x)] : cap8;
                    const uint8_t m = vu < vd ? vu : vd;
                    const uint8_t cand = m > static_cast<uint8_t>(k) ? m : static_cast<uint8_t>(k);
                    if (cand < b) b = cand;
                }
                outRow[x] = b;
                if (b == 1u) {
                    bnd_pixels.push_back(static_cast<int32_t>(rowOff) + x);
                }
            }
        }
    }
    out.filled_pixels = filled_cnt;
    if (filled_cnt < static_cast<uint64_t>(room_min_px)) return out;

    // 3. Split filled region into open "rooms" (4-connected components with clearance > r_core)
    //    using AVX2 scanline span flood into int16_t room (no 12.5 MB sort, zero divisions!).
    std::vector<int16_t> room(n, int16_t{-1});
    std::vector<int32_t> room_area;
    std::vector<uint32_t> room_min_dist;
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
    int32_t qualifying_rooms = 0;
    const uint8_t rc8 = static_cast<uint8_t>(r_core);
    const uint8_t* cdPtr = clear_d.data();
    int16_t* rmPtr = room.data();

    for (int32_t y0 = 0; y0 < h; ++y0) {
        const size_t row0 = static_cast<size_t>(y0) * static_cast<size_t>(w);
        int32_t x0 = 0;
        auto floodRoomFrom = [&](int32_t sx, int32_t sy) {
            if (room_area.size() >= 32000u) return;
            const int16_t id = static_cast<int16_t>(room_area.size());
            int32_t area = 0;
            uint32_t min_d = kUn;
            span_stack.clear();
            span_stack.push_back(SpanItem{sy, sx, sx, -1, 0, -1});
            while (!span_stack.empty()) {
                const SpanItem sp = span_stack.back();
                span_stack.pop_back();
                const size_t ro = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                const uint8_t* cRow = cdPtr + ro;
                int16_t* rRow = rmPtr + ro;
                const uint32_t* dRow = dist + ro;
                int32_t x = sp.x0;
                while (x <= sp.x1) {
                    if (cRow[x] <= rc8 || rRow[x] >= 0) { ++x; continue; }
                    int32_t lx = x;
                    while (lx > 0 && cRow[lx - 1] > rc8 && rRow[lx - 1] < 0) --lx;
                    int32_t rx = x;
                    while (rx + 1 < w && cRow[rx + 1] > rc8 && rRow[rx + 1] < 0) ++rx;
                    for (int32_t cx = lx; cx <= rx; ++cx) {
                        rRow[cx] = id;
                        if (dRow[cx] < min_d) min_d = dRow[cx];
                    }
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
            room_min_dist.push_back(min_d);
            if (area >= room_min_px) ++qualifying_rooms;
        };
#if defined(__AVX2__)
        const __m256i vCap = _mm256_set1_epi8(static_cast<char>(cap8));
        for (; x0 + 32 <= w; x0 += 32) {
            const __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cdPtr + row0 + x0));
            const __m256i isCore = _mm256_cmpeq_epi8(vc, vCap);
            uint32_t m = static_cast<uint32_t>(_mm256_movemask_epi8(isCore));
            while (m != 0u) {
                const int32_t bit = static_cast<int32_t>(std::countr_zero(m));
                const int32_t cx = x0 + bit;
                if (rmPtr[row0 + static_cast<size_t>(cx)] < 0) {
                    floodRoomFrom(cx, y0);
                }
                m &= m - 1u;
            }
        }
#endif
        for (; x0 < w; ++x0) {
            if (cdPtr[row0 + static_cast<size_t>(x0)] > rc8 && rmPtr[row0 + static_cast<size_t>(x0)] < 0) {
                floodRoomFrom(x0, y0);
            }
        }
    }

    // 4. Only allocate widest-path buffers & room pixel lists when >= 2 qualifying rooms exist!
    if (qualifying_rooms >= 2) {
        std::vector<int32_t> room_order;
        room_order.reserve(room_area.size());
        for (size_t ri = 0; ri < room_area.size(); ++ri) {
            if (room_area[ri] >= room_min_px) room_order.push_back(static_cast<int32_t>(ri));
        }
        std::sort(room_order.begin(), room_order.end(), [&](int32_t a, int32_t b) {
            if (room_min_dist[a] != room_min_dist[b]) return room_min_dist[a] < room_min_dist[b];
            return a < b;
        });

        std::vector<std::vector<int32_t>> room_pixels(room_area.size());
        for (int32_t r : room_order) {
            room_pixels[r].reserve(static_cast<size_t>(room_area[r]));
        }
        for (size_t p = 0; p < n; ++p) {
            const int16_t r = rmPtr[p];
            if (r >= 0 && room_area[static_cast<size_t>(r)] >= room_min_px) {
                room_pixels[static_cast<size_t>(r)].push_back(static_cast<int32_t>(p));
            }
        }

        std::vector<uint8_t> entered(room_area.size(), 0u);
        std::vector<int32_t> entered_frontier;
        int32_t home = -1;

        std::vector<uint8_t> best_cap(n, 0u);
        std::vector<int32_t> par(n, -1);
        std::vector<int32_t> touched;
        std::vector<std::vector<int32_t>> buckets(static_cast<size_t>(kMaxCap) + 1u);

        constexpr size_t kMaxLeakPins = 12u;
        for (int32_t r : room_order) {
            if (entered[r]) continue;
            if (home < 0) {
                home = r;
                entered[r] = 1u;
                for (int32_t p : room_pixels[r]) {
                    const int32_t px = p % w, py = p / w;
                    if ((px > 0 && room[p - 1] != r) || (px < w - 1 && room[p + 1] != r) ||
                        (py > 0 && room[p - w] != r) || (py < h - 1 && room[p + w] != r)) {
                        entered_frontier.push_back(p);
                    }
                }
                continue;
            }
            if (out.leak_pins.size() >= kMaxLeakPins) break;

            for (int32_t t : touched) {
                best_cap[t] = 0u;
                par[t] = -1;
            }
            touched.clear();
            for (auto& b : buckets) b.clear();

            for (size_t ri = 0; ri < room_area.size(); ++ri) {
                if (!entered[ri]) continue;
                for (int32_t p : room_pixels[ri]) {
                    best_cap[p] = static_cast<uint8_t>(kMaxCap);
                    touched.push_back(p);
                }
            }
            for (int32_t p : entered_frontier) {
                buckets[kMaxCap].push_back(p);
            }

            int32_t found = -1;
            int32_t lo = 0;
            for (int32_t cap = kMaxCap; cap >= 1 && found < 0; --cap) {
                auto& b = buckets[cap];
                size_t head = 0;
                while (head < b.size()) {
                    const int32_t a = b[head++];
                    if (best_cap[a] != static_cast<uint8_t>(cap)) continue;
                    if (room[a] == r) {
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
                        if (j < 0 || clear_d[j] == 0u) continue;
                        const uint8_t cj = static_cast<uint8_t>(std::min<uint16_t>(clear_d[j], static_cast<uint16_t>(kMaxCap)));
                        const uint8_t nc = (cj < static_cast<uint8_t>(cap)) ? cj : static_cast<uint8_t>(cap);
                        if (nc > best_cap[j]) {
                            if (best_cap[j] == 0u) touched.push_back(j);
                            best_cap[j] = nc;
                            par[j] = a;
                            if (room[j] == r) {
                                found = j;
                                lo = nc;
                                break;
                            }
                            buckets[nc].push_back(j);
                        }
                    }
                    if (found >= 0) break;
                }
            }

            entered[r] = 1u;
            for (int32_t p : room_pixels[r]) {
                const int32_t px = p % w, py = p / w;
                if ((px > 0 && room[p - 1] != r) || (px < w - 1 && room[p + 1] != r) ||
                    (py > 0 && room[p - w] != r) || (py < h - 1 && room[p + w] != r)) {
                    entered_frontier.push_back(p);
                }
            }
            if (found < 0 || lo <= 0 || lo > r_core) continue;

            std::vector<int32_t> path;
            for (int32_t j = found; j >= 0 && path.size() < 200000u; j = par[j]) {
                path.push_back(j);
                if (room[j] >= 0 && room[j] != r) break;
            }
            std::vector<size_t> tie;
            for (size_t q = 0; q < path.size(); ++q) {
                if (clear_d[path[q]] <= static_cast<uint16_t>(lo)) tie.push_back(q);
            }
            if (tie.empty()) continue;

            std::vector<NarrowCutResult> cuts;
            cuts.reserve(tie.size());
            double least = 1e9;
            for (size_t q : tie) {
                const int32_t p = path[q];
                const auto nc = smart_fill_narrow_cut(dist, w, h, static_cast<double>(p % w) + 0.5, static_cast<double>(p / w) + 0.5);
                if (nc.len < least) least = nc.len;
                cuts.push_back(nc);
            }

            std::vector<size_t> thin_idx;
            for (size_t k2 = 0; k2 < tie.size(); ++k2) {
                if (cuts[k2].len <= least + 0.01) thin_idx.push_back(k2);
            }
            if (thin_idx.empty()) continue;
            const size_t pick_k2 = thin_idx[thin_idx.size() >> 1];
            const size_t bi = tie[pick_k2];
            const int32_t best = path[bi];
            const NarrowCutResult cut = cuts[pick_k2];

            if (has_ops && near_open[best]) continue;

            const int32_t bx_l = best % w;
            const int32_t by_l = best / w;
            const double cx = static_cast<double>(bx_l) + 0.5;
            const double cy = static_cast<double>(by_l) + 0.5;
            const int32_t pa = path[std::min(bi + 4u, path.size() - 1u)];
            const int32_t pb = path[(bi >= 4u) ? (bi - 4u) : 0u];
            double dx = -cut.uy;
            double dy =  cut.ux;
            if (dx * static_cast<double>((pb % w) - (pa % w)) + dy * static_cast<double>((pb / w) - (pa / w)) < 0.0) {
                dx = -dx;
                dy = -dy;
            }
            const double ax_c = static_cast<double>(ox) + cx - cut.ux * (cut.e0 + 1.0);
            const double ay_c = static_cast<double>(oy) + cy - cut.uy * (cut.e0 + 1.0);
            const double bx_c = static_cast<double>(ox) + cx + cut.ux * (cut.e1 + 1.0);
            const double by_c = static_cast<double>(oy) + cy + cut.uy * (cut.e1 + 1.0);

            SmartFillLeakPin pin{};
            pin.x        = ox + bx_l;
            pin.y        = oy + by_l;
            pin.width_px = std::max(1, static_cast<int32_t>(std::lround(cut.len - 0.5)));
            pin.bfs_dist = dist[best];
            pin.dir_x    = dx;
            pin.dir_y    = dy;
            pin.ax       = ax_c;
            pin.ay       = ay_c;
            pin.bx       = bx_c;
            pin.by       = by_c;
            pin.dam_cells  = smart_fill_line_cells(ax_c, ay_c, bx_c, by_c, 1.15, ox, oy, ox + w, oy + h);
            pin.disc_cells = smart_fill_line_cells(
                static_cast<double>(ox) + cx, static_cast<double>(oy) + cy,
                static_cast<double>(ox) + cx, static_cast<double>(oy) + cy,
                static_cast<double>(lo) + 1.75, ox, oy, ox + w, oy + h
            );
            out.leak_pins.push_back(std::move(pin));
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
                        if (h8[j] >= 128u || dist[j] != kUn || (has_ops && damPtr[j])) continue;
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
    bool show_pinches = false
) noexcept {
    if (!hdc || !xf.valid) return;
    if (leak_pins.empty() && (!show_pinches || pinch_pins.empty()) && ops.empty() && !drag_active) return;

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

    // 1. Placed virtual dams & openings
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        const bool is_dam = (op.kind == SmartFillOpKind::Dam);
        const bool is_hov = (is_dam && hovered.kind == SmartFillPinHitKind::ClosedDam && hovered.index == i) ||
                            (!is_dam && hovered.kind == SmartFillPinHitKind::OpenedPinch && hovered.index == i);
        const COLORREF col = is_dam ? RGB(230, 148, 36) : RGB(36, 186, 174);
        draw_seg(op.ax, op.ay, op.bx, op.by, col, is_dam ? PS_SOLID : PS_DOT, is_hov ? 3 : 2);
        draw_ring(op.pin_x + 0.5, op.pin_y + 0.5, is_hov ? 9 : 7, col, is_dam, 2);
    }

    // 2. Active leaking gap quiet rings (with localized 0.4s subtle pulse right after leak detection)
    const uint64_t anim_age = (now_ms >= anim_start_ms) ? (now_ms - anim_start_ms) : 9999ULL;
    for (size_t i = 0; i < leak_pins.size(); ++i) {
        const auto& p = leak_pins[i];
        const bool is_hov = (hovered.kind == SmartFillPinHitKind::LeakPin && hovered.index == i);
        const COLORREF col = is_hov ? RGB(255, 72, 64) : RGB(238, 86, 78);
        if (anim_age < 420ULL) {
            const double ph = static_cast<double>(anim_age) / 420.0;
            const int pr = 11 + static_cast<int>(ph * 14.0);
            draw_ring(static_cast<double>(p.x) + 0.5, static_cast<double>(p.y) + 0.5, pr, RGB(244, 130, 122), false, 1);
        }
        if (is_hov) {
            draw_seg(p.ax, p.ay, p.bx, p.by, RGB(255, 160, 48), PS_DASH, 2);
        }
        draw_ring(static_cast<double>(p.x) + 0.5, static_cast<double>(p.y) + 0.5, is_hov ? 12 : 10, col, false, is_hov ? 3 : 2);
    }

    // 3. Blocked pinch pins (Let Through targets — shown only while Ctrl is held)
    if (show_pinches) {
        for (size_t i = 0; i < pinch_pins.size(); ++i) {
            const auto& p = pinch_pins[i];
            const bool is_hov = (hovered.kind == SmartFillPinHitKind::PinchPin && hovered.index == i);
            const COLORREF col = is_hov ? RGB(32, 212, 198) : RGB(44, 178, 168);
            draw_ring(p.x + 0.5, p.y + 0.5, is_hov ? 10 : 8, col, false, 2);
        }
    }

    // 4. Active Shift+drag (virtual dam) or Ctrl+drag (virtual opening) preview line
    if (drag_active) {
        const bool is_dam = (drag_kind == SmartFillOpKind::Dam);
        const COLORREF col = is_dam ? RGB(245, 162, 38) : RGB(36, 206, 192);
        draw_seg(drag_ax, drag_ay, drag_bx, drag_by, col, is_dam ? PS_SOLID : PS_DASH, 3);
    }

    // 5. Compact hover tooltip near hovered pin (only while hovering a pin)
    if (hovered.kind != SmartFillPinHitKind::None) {
        wchar_t tip[96]{};
        if (hovered.kind == SmartFillPinHitKind::LeakPin && hovered.index < leak_pins.size()) {
            std::swprintf(tip, 96, L"%d px gap  \u00B7  Click to close off & unfill", leak_pins[hovered.index].width_px);
        } else if (hovered.kind == SmartFillPinHitKind::ClosedDam) {
            std::swprintf(tip, 96, L"Closed off  \u00B7  Click to reopen");
        } else if (hovered.kind == SmartFillPinHitKind::PinchPin) {
            std::swprintf(tip, 96, L"Blocked pinch  \u00B7  Click to let through");
        } else if (hovered.kind == SmartFillPinHitKind::OpenedPinch) {
            std::swprintf(tip, 96, L"Let through  \u00B7  Click to block again");
        }
        if (tip[0]) {
            HFONT fnt = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ old_f = SelectObject(hdc, fnt);
            SIZE sz{};
            const int tlen = static_cast<int>(std::wcslen(tip));
            GetTextExtentPoint32W(hdc, tip, tlen, &sz);
            int bx = static_cast<int>(std::lround(hovered.wx)) + 16;
            int by = static_cast<int>(std::lround(hovered.wy)) - (sz.cy + 10) / 2;
            const int bw = sz.cx + 16;
            const int bh = sz.cy + 8;
            if (bx + bw + 4 > xf.clip_x1) bx = static_cast<int>(std::lround(hovered.wx)) - bw - 16;
            if (by < xf.clip_y0 + 4) by = xf.clip_y0 + 4;
            if (by + bh + 4 > xf.clip_y1) by = xf.clip_y1 - bh - 4;
            HBRUSH bg = CreateSolidBrush(RGB(28, 30, 36));
            HPEN bd = CreatePen(PS_SOLID, 1, RGB(78, 84, 98));
            HGDIOBJ old_b = SelectObject(hdc, bg);
            HGDIOBJ old_p = SelectObject(hdc, bd);
            RoundRect(hdc, bx, by, bx + bw, by + bh, 8, 8);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(240, 242, 248));
            RECT tr{ bx + 8, by + 4, bx + bw - 8, by + bh - 4 };
            DrawTextW(hdc, tip, tlen, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
            SelectObject(hdc, old_b);
            SelectObject(hdc, old_p);
            SelectObject(hdc, old_f);
            DeleteObject(bg);
            DeleteObject(bd);
            DeleteObject(fnt);
        }
    }

    RestoreDC(hdc, saved);
}

} // namespace csp_turbo
