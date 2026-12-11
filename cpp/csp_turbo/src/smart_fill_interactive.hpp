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
    int32_t x = 0;
    int32_t y = 0;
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
    double len        = 99.0;
    double ux         = 1.0;
    double uy         = 0.0;
    double e0         = 1.0;
    double e1         = 1.0;
    bool   hit_wall_0 = false;
    bool   hit_wall_1 = false;
    bool   valid      = false;
};

// Cast 32 rays (5.625 deg steps) across open interior `is_open` from (cx, cy).
// Rejects cuts that only hit active-box borders on both ends (no real ink wall)
// and prefers cuts roughly perpendicular to the local flow tangent (fx, fy).
inline NarrowCutResult smart_fill_narrow_cut_open(
    const uint8_t* is_open, int32_t w, int32_t h,
    double cx, double cy, double max_ray,
    double fx = 0.0, double fy = 0.0, bool enforce_perp = false,
    double q_step = 0.5
) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    const double step = std::max(0.5, q_step);
    const double flen = std::hypot(fx, fy);
    const bool use_flow = enforce_perp && (flen > 1e-4);
    const double nfx = use_flow ? (fx / flen) : 0.0;
    const double nfy = use_flow ? (fy / flen) : 0.0;

    auto run_search = [&](bool check_perp) noexcept -> NarrowCutResult {
        NarrowCutResult best{};
        best.len = 1e9;
        for (int a = 0; a < 32; ++a) {
            const double th = static_cast<double>(a) * (kPi / 32.0);
            const double ux = std::cos(th);
            const double uy = std::sin(th);
            if (check_perp && std::fabs(ux * nfx + uy * nfy) > 0.72) continue;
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
            // Must hit at least one real ink wall and terminate on both ends (no open-air floating stubs,
            // and never match a fake 2px cut across an active-box corner where both ends are OOB!).
            if (!ha0 || !ha1 || (!hw0 && !hw1)) continue;
            const double len = e0 + e1;
            // Mild preference for two-wall cuts over 1-wall + canvas-edge cuts when nearly tied
            const double score = len + ((hw0 && hw1) ? 0.0 : 0.75);
            const double best_score = best.valid ? (best.len + ((best.hit_wall_0 && best.hit_wall_1) ? 0.0 : 0.75)) : 1e9;
            if (score < best_score) {
                best = NarrowCutResult{ len, ux, uy, e0, e1, hw0, hw1, true };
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
    // Safety cap on absurdly huge canvases (> 16M px active box)
    if (n > 16777216ULL) return out;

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
            for (int32_t yy = y0; yy <= y1; ++yy) {
                std::memset(m.data() + static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(x0),
                            1, static_cast<size_t>(x1 - x0 + 1));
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
    if (filled_cnt < static_cast<uint64_t>(room_min_px) || open_cnt < 16ULL) return out;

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

        // Steepest-ascent on `clear_d` from `seed_idx` to find a guaranteed interior core pixel
        // of the clicked chamber without ever crossing a wall or a narrower bottleneck!
        auto climb_seed_to_thresh = [&](int32_t start_p, uint16_t thresh) noexcept -> int32_t {
            int32_t cur = start_p;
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
            return (cdPtr[cur] > thresh) ? cur : -1;
        };

        struct ScaleEval {
            uint16_t thresh = 0u;
            int32_t  seed_core_p = -1;
            int32_t  seed_area = 0;
            bool     seed_border = false;
            int32_t  other_qual = 0;
            int32_t  max_other_area = 0;
            bool     any_other_in_prev_seed = false;
            int32_t  max_other_in_prev_seed_area = 0;
            bool     any_other_in_prev_seed_border = false;
        };

        std::vector<int16_t> room(n, int16_t{-1});
        std::vector<int32_t> room_area;
        std::vector<uint8_t> room_border;

        auto flood_rooms_at = [&](uint16_t thresh, int32_t seed_p,
                                  int32_t min_seed_area,
                                  bool seed_only,
                                  const std::vector<uint8_t>* prev_seed_mask) -> ScaleEval {
            ScaleEval ev{};
            ev.thresh = thresh;
            ev.seed_core_p = seed_p;
            if (seed_p < 0) return ev;

            std::memset(room.data(), 0xFF, n * sizeof(int16_t));
            room_area.clear();
            room_border.clear();
            int16_t* rmPtr = room.data();

            auto flood_one = [&](int32_t sx, int32_t sy) -> int16_t {
                if (room_area.size() >= 32000u) return int16_t{-1};
                const int16_t id = static_cast<int16_t>(room_area.size());
                int32_t area = 0;
                uint8_t bdr = 0u;
                span_stack.clear();
                span_stack.push_back(SpanItem{sy, sx, sx, -1, 0, -1});
                while (!span_stack.empty()) {
                    const SpanItem sp = span_stack.back();
                    span_stack.pop_back();
                    const size_t ro = static_cast<size_t>(sp.y) * static_cast<size_t>(w);
                    const uint16_t* cRow = cdPtr + ro;
                    int16_t* rRow = rmPtr + ro;
                    if (sp.y == 0 || sp.y == h - 1) bdr = 1u;
                    int32_t x = sp.x0;
                    while (x <= sp.x1) {
                        if (cRow[x] <= thresh || rRow[x] >= 0) { ++x; continue; }
                        int32_t lx = x;
                        while (lx > 0 && cRow[lx - 1] > thresh && rRow[lx - 1] < 0) --lx;
                        int32_t rx = x;
                        while (rx + 1 < w && cRow[rx + 1] > thresh && rRow[rx + 1] < 0) ++rx;
                        if (lx == 0 || rx == w - 1) bdr = 1u;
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
                return id;
            };

            // Room 0 is ALWAYS the seed's room!
            const int16_t sid = flood_one(seed_p % w, seed_p / w);
            if (sid != 0) return ev;
            ev.seed_area   = room_area[0];
            ev.seed_border = (room_border[0] != 0u);
            if (ev.seed_area < min_seed_area || seed_only) return ev;

            // Flood remaining rooms at `thresh` (AVX2 fast-skip over <= thresh runs)
            for (int32_t y0 = 0; y0 < h; ++y0) {
                const size_t ro = static_cast<size_t>(y0) * static_cast<size_t>(w);
                const uint16_t* cRow = cdPtr + ro;
                int16_t* rRow = rmPtr + ro;
                int32_t x0 = 0;
#if defined(__AVX2__)
                // clear_d <= 524 < 32767 so signed _mm256_cmpgt_epi16 is exact!
                const __m256i vTh = _mm256_set1_epi16(static_cast<int16_t>(thresh));
                for (; x0 + 16 <= w; x0 += 16) {
                    const __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cRow + x0));
                    uint32_t m = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpgt_epi16(vc, vTh)));
                    while (m != 0u) {
                        const int32_t bit = static_cast<int32_t>(std::countr_zero(m)) >> 1;
                        const int32_t cx = x0 + bit;
                        if (rRow[cx] < 0) {
                            const bool in_prev = (prev_seed_mask != nullptr) &&
                                                 ((*prev_seed_mask)[ro + static_cast<size_t>(cx)] != 0u);
                            const int16_t id = flood_one(cx, y0);
                            if (id > 0 && room_area[static_cast<size_t>(id)] >= room_min_px) {
                                ++ev.other_qual;
                                const int32_t ra = room_area[static_cast<size_t>(id)];
                                if (ra > ev.max_other_area) ev.max_other_area = ra;
                                if (in_prev) {
                                    ev.any_other_in_prev_seed = true;
                                    if (ra > ev.max_other_in_prev_seed_area) ev.max_other_in_prev_seed_area = ra;
                                    if (room_border[static_cast<size_t>(id)] != 0u) ev.any_other_in_prev_seed_border = true;
                                }
                            }
                        }
                        m &= ~(3u << (bit * 2));
                    }
                }
#endif
                for (; x0 < w; ++x0) {
                    if (cRow[x0] > thresh && rRow[x0] < 0) {
                        const bool in_prev = (prev_seed_mask != nullptr) &&
                                             ((*prev_seed_mask)[ro + static_cast<size_t>(x0)] != 0u);
                        const int16_t id = flood_one(x0, y0);
                        if (id > 0 && room_area[static_cast<size_t>(id)] >= room_min_px) {
                            ++ev.other_qual;
                            const int32_t ra = room_area[static_cast<size_t>(id)];
                            if (ra > ev.max_other_area) ev.max_other_area = ra;
                            if (in_prev) {
                                ev.any_other_in_prev_seed = true;
                                if (ra > ev.max_other_in_prev_seed_area) ev.max_other_in_prev_seed_area = ra;
                                if (room_border[static_cast<size_t>(id)] != 0u) ev.any_other_in_prev_seed_border = true;
                            }
                        }
                    }
                }
            }
            return ev;
        };

        // Build candidate threshold ladder (Chamfer units ~= gap width in px, up to `eff_max_gap`)
        std::vector<uint16_t> ladder;
        if (r_core > 0) {
            const uint16_t t_fixed = static_cast<uint16_t>(std::clamp(r_core * 2, 2, static_cast<int32_t>(cap16) - 1));
            ladder.push_back(t_fixed);
        } else {
            const int32_t t_min_start = (!has_ops && eff_gap >= 10) ? std::max<int32_t>(8, eff_gap) : 8;
            const int32_t t_max_allowed = std::min<int32_t>(
                static_cast<int32_t>(cap16) - 2,
                (any_open_border || open_cnt >= 250000ULL || eff_gap >= 8)
                    ? eff_max_gap
                    : eff_max_gap // Enclosed probe still gated by enclosed_soft_cap + 1.5x dominant-room rule below!
            );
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
        const int32_t enclosed_soft_cap = std::min(eff_max_gap, std::max<int32_t>(10, eff_gap + 8));

        for (size_t li = 0; li < ladder.size(); ++li) {
            const uint16_t T = ladder[li];
            const int32_t sp = climb_seed_to_thresh(seed_idx, T);
            if (sp < 0) break;
            const ScaleEval ev = flood_rooms_at(T, sp, room_min_px, false, have_best ? &best_seed_mask : nullptr);
            if (ev.seed_area < room_min_px) {
                // Tiny pocket fallback (e.g., 14x14 eye leaking through a 2-3px gap into outer canvas)
                if (li == 0 && r_core == 0 && any_open_border && T > 4u) {
                    const int32_t sp4 = climb_seed_to_thresh(seed_idx, 4u);
                    if (sp4 >= 0) {
                        const ScaleEval ev4 = flood_rooms_at(4u, sp4, 16, false, nullptr);
                        if (ev4.seed_area >= 16 && ev4.other_qual >= 1 && !ev4.seed_border) {
                            best_ev = ev4;
                            have_best = true;
                            active_min_seed = 16;
                        }
                    }
                }
                break;
            }
            if (ev.other_qual <= 0) continue;

            // For non-leaked enclosed fills without wide gap_hint, avoid falsely splitting
            // intentional thick internal corridors (> enclosed_soft_cap) unless the split-off
            // room is substantially larger than the clicked chamber (genuine enclosed leak!).
            if (!any_open_border && open_cnt < 250000ULL && static_cast<int32_t>(T) > enclosed_soft_cap &&
                ev.max_other_area < (ev.seed_area * 3) / 2) {
                continue;
            }

            bool take = false;
            if (!have_best) {
                take = true;
            } else if (ev.any_other_in_prev_seed) {
                // Only escalate scale if T genuinely severed a leaked exterior / major room out of best_seed!
                const bool severed_border = best_ev.seed_border && !ev.seed_border;
                const bool severed_major_border = best_ev.seed_border && ev.any_other_in_prev_seed_border &&
                                                  ev.max_other_in_prev_seed_area >= ev.seed_area;
                const bool severed_dominant = (ev.max_other_in_prev_seed_area >= 2 * ev.seed_area) &&
                                              (ev.seed_area * 2 <= best_ev.seed_area);
                if (severed_border || severed_major_border || severed_dominant) {
                    take = true;
                }
            }

            if (take) {
                best_ev = ev;
                have_best = true;
                // If the clicked chamber is already cleanly detached from the canvas border,
                // we don't need to escalate further — stop here for speed and zero over-splitting!
                if (!best_ev.seed_border) {
                    break;
                }
                best_seed_mask.assign(n, 0u);
                for (size_t i = 0; i < n; ++i) {
                    if (room[i] == 0) best_seed_mask[i] = 1u;
                }
            } else if (have_best && !best_ev.seed_border) {
                break;
            }
        }

        // Re-materialize `room[]` at `best_ev.thresh` if a later probe overwrote `room[]`
        if (have_best && (room.empty() || room_area.empty() || best_ev.seed_core_p < 0 ||
                          room[static_cast<size_t>(best_ev.seed_core_p)] != 0 ||
                          room_area[0] != best_ev.seed_area)) {
            (void)flood_rooms_at(best_ev.thresh, best_ev.seed_core_p, active_min_seed, false, nullptr);
        }

        // 3. Iterative Parallel-Gap Peeling strictly from the clicked chamber (`room == 0`)!
        //    Finds ALL open gaps exiting the clicked chamber (1, 2, 3+ parallel gaps),
        //    NEVER absorbs the leaked exterior into `entered` -> ZERO downstream canvas spam!
        if (have_best && best_ev.other_qual >= 1) {
            const uint16_t T = best_ev.thresh;
            const int32_t max_bkt = static_cast<int32_t>(cap16);

            // Build frontier of room 0 (`seed_room`)
            std::vector<int32_t> seed_pixels;
            std::vector<int32_t> seed_frontier;
            seed_pixels.reserve(static_cast<size_t>(best_ev.seed_area));
            for (size_t p = 0; p < n; ++p) {
                if (room[p] == 0) {
                    const int32_t pi = static_cast<int32_t>(p);
                    seed_pixels.push_back(pi);
                    const int32_t px = pi % w;
                    const int32_t py = pi / w;
                    if ((px > 0 && room[p - 1] != 0) || (px + 1 < w && room[p + 1] != 0) ||
                        (py > 0 && room[p - w] != 0) || (py + 1 < h && room[p + w] != 0)) {
                        seed_frontier.push_back(pi);
                    }
                }
            }

            std::vector<uint8_t>  peel_blocked(n, 0u);
            std::vector<uint16_t> best_cap(n, 0u);
            std::vector<int32_t>  par(n, -1);
            std::vector<int32_t>  touched;
            std::vector<std::vector<int32_t>> buckets(static_cast<size_t>(max_bkt) + 1u);

            auto block_segment_in_peel = [&](double ax_l, double ay_l, double bx_l, double by_l, double rad) {
                const auto cells = smart_fill_line_cells(ax_l, ay_l, bx_l, by_l, rad, 0, 0, w, h);
                for (const auto& c : cells) {
                    peel_blocked[static_cast<size_t>(c.y) * static_cast<size_t>(w) + static_cast<size_t>(c.x)] = 1u;
                }
            };

            constexpr size_t kMaxLeakPins = 12u;
            constexpr int32_t kMaxPeelIters = 20;
            for (int32_t iter = 0; iter < kMaxPeelIters && out.leak_pins.size() < kMaxLeakPins; ++iter) {
                for (int32_t t : touched) {
                    best_cap[t] = 0u;
                    par[t] = -1;
                }
                touched.clear();
                for (auto& b : buckets) b.clear();

                for (int32_t p : seed_pixels) {
                    best_cap[p] = cap16;
                    touched.push_back(p);
                }
                for (int32_t p : seed_frontier) {
                    buckets[static_cast<size_t>(max_bkt)].push_back(p);
                }

                int32_t found = -1;
                int32_t lo = 0;
                for (int32_t cap = max_bkt; cap >= 1 && found < 0; --cap) {
                    auto& b = buckets[static_cast<size_t>(cap)];
                    size_t head = 0;
                    while (head < b.size()) {
                        const int32_t a = b[head++];
                        if (best_cap[a] != static_cast<uint16_t>(cap)) continue;
                        const int16_t ra = room[a];
                        if (ra > 0 && room_area[static_cast<size_t>(ra)] >= room_min_px) {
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
                            if (j < 0 || cdPtr[j] == 0u || peel_blocked[j] != 0u) continue;
                            const uint16_t cj = cdPtr[j];
                            const uint16_t nc = (cj < static_cast<uint16_t>(cap)) ? cj : static_cast<uint16_t>(cap);
                            if (nc > best_cap[j]) {
                                if (best_cap[j] == 0u) touched.push_back(j);
                                best_cap[j] = nc;
                                par[j] = a;
                                const int16_t rj = room[j];
                                if (rj > 0 && room_area[static_cast<size_t>(rj)] >= room_min_px) {
                                    found = j;
                                    lo = nc;
                                    break;
                                }
                                buckets[static_cast<size_t>(nc)].push_back(j);
                            }
                        }
                        if (found >= 0) break;
                    }
                }

                if (found < 0 || lo <= 0 || lo > static_cast<int32_t>(T)) break;

                // Backtrack strictly until we re-enter `room == 0` (NEVER truncate on small intermediate bulges!)
                std::vector<int32_t> path;
                for (int32_t j = found; j >= 0 && path.size() < 200000u; j = par[j]) {
                    path.push_back(j);
                    if (room[j] == 0) break;
                }
                if (path.size() < 2u || room[path.back()] != 0) break;

                // Collect bottleneck candidate pixels along `path` (strictly outside room 0,
                // within +1 Chamfer unit of `lo` so diagonal steps are evenly represented).
                std::vector<size_t> tie;
                for (size_t q = 0; q < path.size(); ++q) {
                    const int32_t p = path[q];
                    if (room[p] == 0) continue;
                    if (cdPtr[p] <= static_cast<uint16_t>(std::min<int32_t>(65535, lo + 1))) {
                        tie.push_back(q);
                    }
                }
                if (tie.empty()) {
                    for (size_t q = 0; q < path.size(); ++q) {
                        if (cdPtr[path[q]] <= T) tie.push_back(q);
                    }
                }
                if (tie.empty()) break;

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
                    // Block the bottleneck pixel so peeling cannot loop
                    peel_blocked[path[tie[tie.size() >> 1]]] = 1u;
                    continue;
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

                // Always seal this passage in `peel_blocked` so subsequent iterations find OTHER parallel gaps!
                block_segment_in_peel(ax_l, ay_l, bx_l, by_l, 2.0);
                peel_blocked[best] = 1u;

                const int32_t mid_xi = std::clamp(static_cast<int32_t>(std::floor(mid_x)), 0, w - 1);
                const int32_t mid_yi = std::clamp(static_cast<int32_t>(std::floor(mid_y)), 0, h - 1);
                const int32_t mid_idx = mid_yi * w + mid_xi;

                if (has_ops && (near_open[best] != 0u || near_open[mid_idx] != 0u)) {
                    continue;
                }

                // Deduplicate if a curved/diagonal opening leaked around the thin peel line
                bool dup_near = false;
                for (const auto& prev : out.leak_pins) {
                    const double d = std::hypot((static_cast<double>(ox) + mid_x) - prev.center_x(),
                                                (static_cast<double>(oy) + mid_y) - prev.center_y());
                    if (d <= std::max(6.0, 0.45 * static_cast<double>(prev.width_px) + 3.0)) {
                        dup_near = true;
                        break;
                    }
                }
                if (dup_near) {
                    // Widen peel block along this opening so curved/wide mouths cannot leak again
                    if (cut.len <= 16.0) {
                        const auto disc_l = smart_fill_line_cells(
                            mid_x, mid_y, mid_x, mid_y, 0.5 * cut.len + 2.5, 0, 0, w, h
                        );
                        for (const auto& c : disc_l) {
                            peel_blocked[static_cast<size_t>(c.y) * static_cast<size_t>(w) + static_cast<size_t>(c.x)] = 1u;
                        }
                    } else {
                        block_segment_in_peel(
                            mid_x - cut.ux * (cut.e0 + 4.0), mid_y - cut.uy * (cut.e0 + 4.0),
                            mid_x + cut.ux * (cut.e1 + 4.0), mid_y + cut.uy * (cut.e1 + 4.0),
                            4.5
                        );
                    }
                    continue;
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
                pin.x          = ox + mid_xi;
                pin.y          = oy + mid_yi;
                pin.cx         = cx_c;
                pin.cy         = cy_c;
                pin.has_center = true;
                pin.width_px   = std::max(1, static_cast<int32_t>(std::lround(cut.len - 0.5)));
                pin.bfs_dist   = (dist[mid_idx] != kUn) ? dist[mid_idx] : dist[best];
                pin.dir_x      = dx;
                pin.dir_y      = dy;
                pin.ax         = ax_c;
                pin.ay         = ay_c;
                pin.bx         = bx_c;
                pin.by         = by_c;
                pin.dam_cells  = smart_fill_line_cells(ax_c, ay_c, bx_c, by_c, 1.35, ox, oy, ox + w, oy + h);
                if (cut.len <= 14.0) {
                    pin.disc_cells = smart_fill_line_cells(
                        cx_c, cy_c, cx_c, cy_c, 0.5 * cut.len + 2.0, ox, oy, ox + w, oy + h
                    );
                } else {
                    // For wide gaps, fallback seal uses a thicker deeper-anchored straight dam segment (no giant round blob!)
                    pin.disc_cells = smart_fill_line_cells(
                        static_cast<double>(ox) + mid_x - cut.ux * (cut.e0 + 4.0),
                        static_cast<double>(oy) + mid_y - cut.uy * (cut.e0 + 4.0),
                        static_cast<double>(ox) + mid_x + cut.ux * (cut.e1 + 4.0),
                        static_cast<double>(oy) + mid_y + cut.uy * (cut.e1 + 4.0),
                        3.0, ox, oy, ox + w, oy + h
                    );
                }
                out.leak_pins.push_back(std::move(pin));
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
        draw_ring(op.pin_x, op.pin_y, is_hov ? 9 : 7, col, is_dam, 2);
    }

    // 2. Active leaking gap quiet rings + subtle cut span (localized 0.4s pulse on detection)
    const uint64_t anim_age = (now_ms >= anim_start_ms) ? (now_ms - anim_start_ms) : 9999ULL;
    for (size_t i = 0; i < leak_pins.size(); ++i) {
        const auto& p = leak_pins[i];
        const double pcx = p.center_x();
        const double pcy = p.center_y();
        const bool is_hov = (hovered.kind == SmartFillPinHitKind::LeakPin && hovered.index == i);
        const COLORREF col = is_hov ? RGB(255, 72, 64) : RGB(238, 86, 78);
        if (anim_age < 420ULL) {
            const double ph = static_cast<double>(anim_age) / 420.0;
            const int pr = 11 + static_cast<int>(ph * 14.0);
            draw_ring(pcx, pcy, pr, RGB(244, 130, 122), false, 1);
        }
        if (is_hov) {
            draw_seg(p.ax, p.ay, p.bx, p.by, RGB(255, 160, 48), PS_DASH, 2);
        } else if (p.ax != p.bx || p.ay != p.by) {
            double sx0 = 0.0, sy0 = 0.0, sx1 = 0.0, sy1 = 0.0;
            if (xf.canvas_to_client(p.ax, p.ay, sx0, sy0) &&
                xf.canvas_to_client(p.bx, p.by, sx1, sy1) &&
                std::hypot(sx1 - sx0, sy1 - sy0) >= 6.0) {
                draw_seg(p.ax, p.ay, p.bx, p.by, RGB(238, 110, 102), PS_DOT, 1);
            }
        }
        draw_ring(pcx, pcy, is_hov ? 12 : 10, col, false, is_hov ? 3 : 2);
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
