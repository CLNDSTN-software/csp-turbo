#include "smart_trace_loops.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "smart_math.hpp"
#include "smart_sections.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

struct LoopStep {
  std::int32_t y = 0;
  std::int32_t x = 0;
  std::int32_t side = 0;
  std::int32_t vx = 0;
  std::int32_t vy = 0;
};

inline void emitVertexEdge(std::int32_t vx, std::int32_t vy, std::int32_t vw, std::int32_t side,
                           std::uint8_t* edgeMask, std::vector<std::size_t>& activeVerts) {
  const std::size_t vi = idx2d(vx, vy, vw);
  if (edgeMask[vi] == 0) {
    activeVerts.push_back(vi);
  }
  edgeMask[vi] = static_cast<std::uint8_t>(edgeMask[vi] | (1U << static_cast<unsigned>(side)));
}

void collectBoundaryEdgesSinglePass(std::span<const std::uint8_t> inside, std::int32_t w,
                                    std::int32_t h, std::vector<std::uint8_t>& edgeMask,
                                    std::vector<std::size_t>& activeVerts) {
  const std::int32_t vw = w + 1;
  const std::size_t vn = static_cast<std::size_t>(vw) * static_cast<std::size_t>(h + 1);
  edgeMask.assign(vn, 0);
  activeVerts.clear();
  std::uint8_t* em = edgeMask.data();
  const std::uint8_t* inPtr = inside.data();

  auto emitPixel = [&](std::int32_t x, std::int32_t y, std::size_t ci) {
    if (y == 0 || inPtr[ci - static_cast<std::size_t>(w)] == 0) {
      emitVertexEdge(x, y, vw, 0, em, activeVerts);
    }
    if (x + 1 == w || inPtr[ci + 1] == 0) {
      emitVertexEdge(x + 1, y, vw, 1, em, activeVerts);
    }
    if (y + 1 == h || inPtr[ci + static_cast<std::size_t>(w)] == 0) {
      emitVertexEdge(x + 1, y + 1, vw, 2, em, activeVerts);
    }
    if (x == 0 || inPtr[ci - 1] == 0) {
      emitVertexEdge(x, y + 1, vw, 3, em, activeVerts);
    }
  };

#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
#endif
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::uint8_t* curRow = inPtr + rowOff;
    std::int32_t x = 0;
#if defined(__AVX2__)
    if (y > 0 && y + 1 < h) {
      if (w > 0 && curRow[0] != 0) {
        emitPixel(0, y, rowOff);
      }
      x = 1;
      const std::uint8_t* upRow = curRow - w;
      const std::uint8_t* dnRow = curRow + w;
      for (; x + 32 < w; x += 32) {
        const __m256i vC = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curRow + x));
        if (_mm256_testz_si256(vC, vC)) {
          continue;
        }
        const __m256i vU = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(upRow + x));
        const __m256i vD = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dnRow + x));
        const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curRow + x - 1));
        const __m256i vR = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curRow + x + 1));
        const __m256i vAll =
            _mm256_and_si256(_mm256_and_si256(vC, vU), _mm256_and_si256(vD, _mm256_and_si256(vL, vR)));
        const __m256i vBnd = _mm256_andnot_si256(vAll, vC);
        if (_mm256_testz_si256(vBnd, vBnd)) {
          continue;
        }
        std::uint32_t m =
            ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vBnd, vZero)));
        while (m != 0U) {
          const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
          const std::int32_t cx = x + bit;
          emitPixel(cx, y, rowOff + static_cast<std::size_t>(cx));
          m &= m - 1U;
        }
      }
    } else {
      for (; x + 32 <= w; x += 32) {
        const __m256i vC = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curRow + x));
        if (_mm256_testz_si256(vC, vC)) {
          continue;
        }
        std::uint32_t m =
            ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vC, vZero)));
        while (m != 0U) {
          const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
          const std::int32_t cx = x + bit;
          emitPixel(cx, y, rowOff + static_cast<std::size_t>(cx));
          m &= m - 1U;
        }
      }
    }
#endif
    for (; x < w; ++x) {
      if (curRow[x] != 0) {
        emitPixel(x, y, rowOff + static_cast<std::size_t>(x));
      }
    }
  }
}

std::vector<LoopStep> walkOneBoundaryLoop(std::size_t startVi, std::int32_t vw,
                                          std::uint8_t* edgeMask) {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kStart = {
      {{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
  auto vx = static_cast<std::int32_t>(startVi % static_cast<std::size_t>(vw));
  auto vy = static_cast<std::int32_t>(startVi / static_cast<std::size_t>(vw));
  const std::int32_t firstVx = vx;
  const std::int32_t firstVy = vy;

  const std::uint32_t m0 = edgeMask[startVi];
  std::int32_t side = 31 - static_cast<std::int32_t>(std::countl_zero(m0));
  edgeMask[startVi] = static_cast<std::uint8_t>(m0 & ~(1U << static_cast<unsigned>(side)));
  std::int32_t x = vx - kStart[static_cast<std::size_t>(side)].first;
  std::int32_t y = vy - kStart[static_cast<std::size_t>(side)].second;

  std::vector<LoopStep> loop;
  loop.reserve(64);
  while (true) {
    loop.push_back(LoopStep{y, x, side, vx, vy});
    const std::int32_t endSide = (side + 1) & 3;
    vx = x + kStart[static_cast<std::size_t>(endSide)].first;
    vy = y + kStart[static_cast<std::size_t>(endSide)].second;
    if (vx == firstVx && vy == firstVy) {
      break;
    }
    const std::size_t vi = idx2d(vx, vy, vw);
    const std::uint32_t mask = edgeMask[vi];
    const std::int32_t s0 = static_cast<std::int32_t>(std::countr_zero(mask));
    std::int32_t picked = s0;
    const std::uint32_t rem = mask & (mask - 1U);
    if (rem != 0U) {
      const std::int32_t s1 = 31 - static_cast<std::int32_t>(std::countl_zero(mask));
      const std::int32_t x1 = vx - kStart[static_cast<std::size_t>(s1)].first;
      const std::int32_t y1 = vy - kStart[static_cast<std::size_t>(s1)].second;
      if (y1 == y && x1 == x) {
        picked = s1;
      }
    }
    edgeMask[vi] = static_cast<std::uint8_t>(mask & ~(1U << static_cast<unsigned>(picked)));
    x = vx - kStart[static_cast<std::size_t>(picked)].first;
    y = vy - kStart[static_cast<std::size_t>(picked)].second;
    side = picked;
  }
  return loop;
}

std::vector<std::vector<LoopStep>> findLoops(std::span<const std::uint8_t> inside, std::int32_t w,
                                             std::int32_t h, Stage3Scratch& scratch) {
  const std::int32_t vw = w + 1;
  collectBoundaryEdgesSinglePass(inside, w, h, scratch.edgeMask, scratch.activeVerts);
  std::uint8_t* em = scratch.edgeMask.data();
  std::vector<std::vector<LoopStep>> loops;
  for (const std::size_t startVi : scratch.activeVerts) {
    while (em[startVi] != 0) {
      loops.push_back(walkOneBoundaryLoop(startVi, vw, em));
    }
  }
  return loops;
}

struct CurveEval {
  bool valid = false;
  bool quadratic = false;
  double bx = 0.0;
  double by = 0.0;
  double dxU = 0.0;
  double dyU = 0.0;
  double nxU = 0.0;
  double nyU = 0.0;
  double endT = 0.0;
  double c0 = 0.0;
  double c1 = 0.0;
  double c2 = 0.0;

  [[nodiscard]] Point2d at(double u) const noexcept {
    const double tt = endT + u;
    const double nv = quadratic ? (c0 + (tt * (c1 + (tt * c2)))) : (c0 + (tt * c1));
    return Point2d{.x = bx + (tt * dxU) + (nv * nxU), .y = by + (tt * dyU) + (nv * nyU)};
  }
};

CurveEval fitCurve(std::span<const Point2d> points, bool linearOnly) {
  CurveEval ev;
  const std::size_t n = points.size();
  if (n < 2) {
    return ev;
  }
  const double ox = points[0].x;
  const double oy = points[0].y;
  double mx = 0.0;
  double my = 0.0;
  for (const Point2d p : points) {
    mx += p.x - ox;
    my += p.y - oy;
  }
  mx /= static_cast<double>(n);
  my /= static_cast<double>(n);

  double cxx = 0.0;
  double cxy = 0.0;
  double cyy = 0.0;
  for (const Point2d p : points) {
    const double dx = (p.x - ox) - mx;
    const double dy = (p.y - oy) - my;
    cxx += dx * dx;
    cxy += dx * dy;
    cyy += dy * dy;
  }
  const double diff = cxx - cyy;
  const double disc = fsqrt((diff * diff) + (4.0 * cxy * cxy));
  const double lam1 = 0.5 * (cxx + cyy + disc);
  double vx = 0.0;
  double vy = 0.0;
  if (std::abs(cxy) > 1e-12) {
    vx = lam1 - cyy;
    vy = cxy;
  } else if (cxx >= cyy) {
    vx = 1.0;
  } else {
    vy = 1.0;
  }
  const double vn = fsqrt((vx * vx) + (vy * vy));
  if (vn < 1e-12) {
    return ev;
  }
  double dxU = vx / vn;
  double dyU = vy / vn;
  if ((dxU * (points.back().x - ox)) + (dyU * (points.back().y - oy)) < 0.0) {
    dxU = -dxU;
    dyU = -dyU;
  }
  const double nxU = -dyU;
  const double nyU = dxU;

  std::vector<double> ts(n);
  std::vector<double> ns(n);
  for (std::size_t i = 0; i < n; ++i) {
    const double rx = (points[i].x - ox) - mx;
    const double ry = (points[i].y - oy) - my;
    ts[i] = (rx * dxU) + (ry * dyU);
    ns[i] = (rx * nxU) + (ry * nyU);
  }
  ev.bx = ox + mx;
  ev.by = oy + my;
  ev.dxU = dxU;
  ev.dyU = dyU;
  ev.nxU = nxU;
  ev.nyU = nyU;
  ev.endT = ts.back();

  const auto sol1 = fitPoly1(ts, ns);
  if (!linearOnly && n >= kCurvedFitMin) {
    if (const auto sol2 = fitPoly2(ts, ns)) {
      // Fix 2d: Reject bogus quadratic overfit on straight walls with small periodic ripple.
      bool keepQuad = true;
      if (sol1.has_value()) {
        double ss1 = 0.0;
        double ss2 = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
          const double t = ts[i];
          const double e1 = ns[i] - (sol1->first + (sol1->second * t));
          const double e2 = ns[i] - (sol2->x + (sol2->y * t) + (sol2->z * t * t));
          ss1 += e1 * e1;
          ss2 += e2 * e2;
        }
        const double invN = 1.0 / static_cast<double>(n);
        const double rms1 = fsqrt(ss1 * invN);
        const double rms2 = fsqrt(ss2 * invN);
        if (rms1 < 0.08 && rms2 > (0.70 * rms1)) {
          keepQuad = false;
        }
      }
      if (keepQuad) {
        ev.valid = true;
        ev.quadratic = true;
        ev.c0 = sol2->x;
        ev.c1 = sol2->y;
        ev.c2 = sol2->z;
        return ev;
      }
    }
  }
  if (sol1.has_value()) {
    ev.valid = true;
    ev.quadratic = false;
    ev.c0 = sol1->first;
    ev.c1 = sol1->second;
  }
  return ev;
}

bool onInk(std::span<const std::uint8_t> free, std::int32_t w, std::int32_t h, Point2d p) noexcept {
  for (const double dx : {-kEdgeTol, kEdgeTol}) {
    const auto xi = static_cast<std::int32_t>(std::floor(p.x + dx + 0.5));
    if (xi < 0 || xi >= w) {
      continue;
    }
    for (const double dy : {-kEdgeTol, kEdgeTol}) {
      const auto yi = static_cast<std::int32_t>(std::floor(p.y + dy + 0.5));
      if (yi >= 0 && yi < h && free[idx2d(xi, yi, w)] != 0) {
        return true;
      }
    }
  }
  return false;
}

bool inInk(std::span<const std::uint8_t> free, std::int32_t w, std::int32_t h, Point2d a,
           Point2d b) noexcept {
  const auto n = std::max(static_cast<std::int32_t>(std::ceil(2.0 * dist(a, b))), 1);
  const double inv = 1.0 / static_cast<double>(n);
  const double dx = (b.x - a.x) * inv;
  const double dy = (b.y - a.y) * inv;
  for (std::int32_t i = 0; i <= n; ++i) {
    if (!onInk(free, w, h,
               Point2d{.x = a.x + (dx * static_cast<double>(i)),
                       .y = a.y + (dy * static_cast<double>(i))})) {
      return false;
    }
  }
  return true;
}

std::vector<Point2d> followCurve(std::span<const std::uint8_t> free, std::int32_t w, std::int32_t h,
                                 std::span<const Point2d> points, bool linearOnly) {
  const Point2d p0 = points.back();
  std::vector<Point2d> path = {p0};
  const CurveEval ev = fitCurve(points, linearOnly);
  if (!ev.valid) {
    return path;
  }
  const double mr2 = kMostReach * kMostReach;
  for (double u = 0.5; u <= kMostReach; u += 0.5) {
    const Point2d q = ev.at(u);
    if (dist2(p0, q) > mr2 || !onInk(free, w, h, q)) {
      break;
    }
    path.push_back(q);
  }
  return path;
}

bool passesTarget(std::span<const Point2d> points, Point2d target, bool linearOnly) {
  const CurveEval ev = fitCurve(points, linearOnly);
  if (!ev.valid) {
    return false;
  }
  const double reach = dist(points.back(), target);
  if (reach > kMostReach) {
    return false;
  }
  for (double u = 0.0; u <= reach + 1.0; u += 0.25) {
    if (dist2(ev.at(u), target) <= 0.25) {
      return true;
    }
  }
  return false;
}

std::optional<Point2d> crossSegments(Point2d a0, Point2d a1, Point2d b0, Point2d b1) noexcept {
  const double rx = a1.x - a0.x;
  const double ry = a1.y - a0.y;
  const double sx = b1.x - b0.x;
  const double sy = b1.y - b0.y;
  const double den = (rx * sy) - (ry * sx);
  if (std::abs(den) < 1e-12) {
    return std::nullopt;
  }
  const double inv = 1.0 / den;
  const double t = (((b0.x - a0.x) * sy) - ((b0.y - a0.y) * sx)) * inv;
  const double u = (((b0.x - a0.x) * ry) - ((b0.y - a0.y) * rx)) * inv;
  if (t >= -1e-9 && t <= 1.0 + 1e-9 && u >= -1e-9 && u <= 1.0 + 1e-9) {
    return Point2d{.x = a0.x + (t * rx), .y = a0.y + (t * ry)};
  }
  return std::nullopt;
}

struct PolyCross {
  bool found = false;
  std::size_t idxA = 0;
  std::size_t idxB = 0;
  Point2d pt{};
};

PolyCross findEarliestCross(std::span<const Point2d> fa, std::span<const Point2d> fb) noexcept {
  PolyCross best;
  std::size_t bestSum = 0;
  for (std::size_t i = 0; i + 1 < fa.size(); ++i) {
    if (best.found && i >= bestSum) {
      break;
    }
    for (std::size_t j = 0; j + 1 < fb.size(); ++j) {
      if (best.found && i + j >= bestSum) {
        break;
      }
      if (const auto v = crossSegments(fa[i], fa[i + 1], fb[j], fb[j + 1])) {
        best = PolyCross{.found = true, .idxA = i, .idxB = j, .pt = *v};
        bestSum = i + j;
      }
    }
  }
  return best;
}

double sampleBilinearH8(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                        Point2d p) noexcept {
  const double x = std::clamp(p.x, 0.0, static_cast<double>(w - 1));
  const double y = std::clamp(p.y, 0.0, static_cast<double>(h - 1));
  const auto x0 = static_cast<std::int32_t>(std::floor(x));
  const auto y0 = static_cast<std::int32_t>(std::floor(y));
  const std::int32_t x1 = std::min(x0 + 1, w - 1);
  const std::int32_t y1 = std::min(y0 + 1, h - 1);
  const double fx = x - static_cast<double>(x0);
  const double fy = y - static_cast<double>(y0);
  const double w00 = (1.0 - fx) * (1.0 - fy);
  const double w10 = fx * (1.0 - fy);
  const double w01 = (1.0 - fx) * fy;
  const double w11 = fx * fy;
  const double v00 = static_cast<double>(h8[idx2d(x0, y0, w)]);
  const double v10 = static_cast<double>(h8[idx2d(x1, y0, w)]);
  const double v01 = static_cast<double>(h8[idx2d(x0, y1, w)]);
  const double v11 = static_cast<double>(h8[idx2d(x1, y1, w)]);
  return ((w00 * v00) + (w11 * v11)) + ((w10 * v10) + (w01 * v01));
}

double localPointMaxH8(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                       Point2d p) noexcept {
  const auto x0 = std::max<std::int32_t>(static_cast<std::int32_t>(std::ceil(p.x - 1.0)), 0);
  const auto x1 = std::min<std::int32_t>(static_cast<std::int32_t>(std::floor(p.x + 1.0)), w - 1);
  const auto y0 = std::max<std::int32_t>(static_cast<std::int32_t>(std::ceil(p.y - 1.0)), 0);
  const auto y1 = std::min<std::int32_t>(static_cast<std::int32_t>(std::floor(p.y + 1.0)), h - 1);
  std::uint8_t best = 0;
  for (std::int32_t yi = y0; yi <= y1; ++yi) {
    for (std::int32_t xi = x0; xi <= x1; ++xi) {
      best = std::max(best, h8[idx2d(xi, yi, w)]);
    }
  }
  return static_cast<double>(best);
}

double localGapRidgeH8(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                       std::span<const Point2d> before, std::span<const Point2d> after) noexcept {
  if (h8.empty()) {
    return 0.0;
  }
  double rA = 0.0;
  const std::size_t nA = std::min<std::size_t>(before.size(), 3);
  for (std::size_t i = 0; i < nA; ++i) {
    rA = std::max(rA, localPointMaxH8(h8, w, h, before[before.size() - 1 - i]));
  }
  double rB = 0.0;
  const std::size_t nB = std::min<std::size_t>(after.size(), 3);
  for (std::size_t i = 0; i < nB; ++i) {
    rB = std::max(rB, localPointMaxH8(h8, w, h, after[i]));
  }
  if (rA > 0.0 && rB > 0.0) {
    return std::min(rA, rB);
  }
  return std::max(rA, rB);
}

bool inStrokeCore(std::span<const std::uint8_t> mask, std::span<const std::uint8_t> h8,
                  std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                  double ridgeH, bool strictExposed, Point2d p) noexcept {
  if (!onInk(mask, w, h, p)) {
    return false;
  }
  if (h8.empty() || ridgeH <= 1.0) {
    return true;
  }
  if (p.x < -0.5 || p.x > static_cast<double>(w - 1) + 0.5 || p.y < -0.5 ||
      p.y > static_cast<double>(h - 1) + 0.5) {
    return false;
  }
  // Bilinear density floor relative to local stroke ridge (D4-symmetric; keeps thin 1px strokes &
  // low-opacity markers while stopping rays before faint outer AA fringes).
  const double hb = sampleBilinearH8(h8, w, h, p);
  const double floorRatio = strictExposed ? 0.45 : 0.40;
  if (hb < (floorRatio * ridgeH)) {
    return false;
  }
  // In Fix 2e wedge extensions (strictExposed), also reject exposed outer-skirt pixels
  // (h8 < 0.72 * ridgeH directly 4-adjacent to clear exterior O) in an exact D4-symmetric way.
  if (strictExposed && !lab0.empty()) {
    const auto x0 = std::max<std::int32_t>(static_cast<std::int32_t>(std::ceil(p.x - 0.5)), 0);
    const auto x1 = std::min<std::int32_t>(static_cast<std::int32_t>(std::floor(p.x + 0.5)), w - 1);
    const auto y0 = std::max<std::int32_t>(static_cast<std::int32_t>(std::ceil(p.y - 0.5)), 0);
    const auto y1 = std::min<std::int32_t>(static_cast<std::int32_t>(std::floor(p.y + 0.5)), h - 1);
    const double exposedCut = 0.72 * ridgeH;
    bool anySolidPixel = false;
    for (std::int32_t yi = y0; yi <= y1; ++yi) {
      for (std::int32_t xi = x0; xi <= x1; ++xi) {
        const std::size_t ci = idx2d(xi, yi, w);
        const double hv = static_cast<double>(h8[ci]);
        if (hv < (0.40 * ridgeH)) {
          continue;
        }
        if (hv < exposedCut) {
          const bool touchesClearO =
              (xi > 0 && h8[ci - 1] == 0u && lab0[ci - 1] == 2) ||
              (xi + 1 < w && h8[ci + 1] == 0u && lab0[ci + 1] == 2) ||
              (yi > 0 && h8[ci - static_cast<std::size_t>(w)] == 0u &&
               lab0[ci - static_cast<std::size_t>(w)] == 2) ||
              (yi + 1 < h && h8[ci + static_cast<std::size_t>(w)] == 0u &&
               lab0[ci + static_cast<std::size_t>(w)] == 2);
          if (touchesClearO) {
            continue;
          }
        }
        anySolidPixel = true;
      }
    }
    if (!anySolidPixel) {
      return false;
    }
  }
  return true;
}

bool inStrokeCoreSeg(std::span<const std::uint8_t> mask, std::span<const std::uint8_t> h8,
                     std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                     double ridgeH, bool strictExposed, Point2d a, Point2d b) noexcept {
  const auto n = std::max(static_cast<std::int32_t>(std::ceil(2.0 * dist(a, b))), 1);
  const double inv = 1.0 / static_cast<double>(n);
  const double dx = (b.x - a.x) * inv;
  const double dy = (b.y - a.y) * inv;
  for (std::int32_t i = 0; i <= n; ++i) {
    if (!inStrokeCore(mask, h8, lab0, w, h, ridgeH, strictExposed,
                      Point2d{.x = a.x + (dx * static_cast<double>(i)),
                              .y = a.y + (dy * static_cast<double>(i))})) {
      return false;
    }
  }
  return true;
}

std::vector<Point2d> followCurveCore(std::span<const std::uint8_t> mask,
                                     std::span<const std::uint8_t> h8,
                                     std::span<const std::int8_t> lab0, std::int32_t w,
                                     std::int32_t h, double ridgeH, bool strictExposed,
                                     std::span<const Point2d> points, bool linearOnly) {
  const Point2d p0 = points.back();
  std::vector<Point2d> path = {p0};
  const CurveEval ev = fitCurve(points, linearOnly);
  if (!ev.valid) {
    return path;
  }
  const double mr2 = kMostReach * kMostReach;
  for (double u = 0.5; u <= kMostReach; u += 0.5) {
    const Point2d q = ev.at(u);
    if (dist2(p0, q) > mr2 || !inStrokeCore(mask, h8, lab0, w, h, ridgeH, strictExposed, q)) {
      break;
    }
    path.push_back(q);
  }
  return path;
}

std::optional<std::vector<Point2d>> closeGap(std::span<const std::uint8_t> free,
                                             std::span<const std::uint8_t> h8,
                                             std::span<const std::int8_t> lab0, std::int32_t w,
                                             std::int32_t h, std::span<const Point2d> before,
                                             std::span<const Point2d> after, bool linA, bool linB) {
  const Point2d pa = before.back();
  const Point2d pb = after.front();
  const double dAb2 = dist2(pa, pb);
  if (dAb2 > kMostReach * kMostReach) {
    return std::nullopt;
  }
  const double ridgeH = localGapRidgeH8(h8, w, h, before, after);
  std::vector<Point2d> afterRev(after.rbegin(), after.rend());
  if (inInk(free, w, h, pa, pb)) {
    const bool isShort = before.size() < 2 || after.size() < 2;
    if ((isShort && dAb2 <= (4.0 * kJoined2)) ||
        (passesTarget(before, pb, linA) && passesTarget(afterRev, pa, linB))) {
      return std::vector<Point2d>{};
    }
  }
  const std::vector<Point2d> fa =
      followCurveCore(free, h8, lab0, w, h, ridgeH, false, before, linA);
  const std::vector<Point2d> fb =
      followCurveCore(free, h8, lab0, w, h, ridgeH, false, afterRev, linB);
  const PolyCross hit = findEarliestCross(fa, fb);
  if (hit.found) {
    std::vector<Point2d> joined;
    joined.reserve(hit.idxA + hit.idxB + 1);
    for (std::size_t i = 1; i <= hit.idxA; ++i) {
      joined.push_back(fa[i]);
    }
    joined.push_back(hit.pt);
    for (std::size_t j = hit.idxB; j >= 1; --j) {
      joined.push_back(fb[j]);
    }
    return joined;
  }
  // Fix 2e: Linear corner retry + bounded converging-wedge closure within u <= kMostReach (22.0).
  if (before.size() >= 2 && after.size() >= 2) {
    const double bax = before.back().x - before.front().x;
    const double bay = before.back().y - before.front().y;
    const double abx = after.back().x - after.front().x;
    const double aby = after.back().y - after.front().y;
    const double la = fsqrt((bax * bax) + (bay * bay));
    const double lb = fsqrt((abx * abx) + (aby * aby));
    const bool isCornerTurn = !(la > 1e-6 && lb > 1e-6 &&
                                ((((bax * abx) + (bay * aby)) / (la * lb)) > 0.5));
    if (isCornerTurn) {
      const std::vector<Point2d> faS =
          followCurveCore(free, h8, lab0, w, h, ridgeH, true, before, true);
      const std::vector<Point2d> fbS =
          followCurveCore(free, h8, lab0, w, h, ridgeH, true, afterRev, true);
      const PolyCross hitL = findEarliestCross(faS, fbS);
      if (hitL.found) {
        std::vector<Point2d> joined;
        joined.reserve(hitL.idxA + hitL.idxB + 1);
        for (std::size_t i = 1; i <= hitL.idxA; ++i) {
          joined.push_back(faS[i]);
        }
        joined.push_back(hitL.pt);
        for (std::size_t j = hitL.idxB; j >= 1; --j) {
          joined.push_back(fbS[j]);
        }
        return joined;
      }
      if (faS.size() >= 3 && fbS.size() >= 3) {
        // Symmetric closest tip-end pair: if one ray reached solid tip edge first, match the
        // opposite ray at its closest point to that tip (exact D4 symmetry, zero outer overshoot!).
        std::size_t endA = faS.size() - 1;
        std::size_t endB = fbS.size() - 1;
        const Point2d tipA = faS.back();
        const Point2d tipB = fbS.back();
        std::size_t bestJ = endB;
        double dA2 = dist2(tipA, fbS[endB]);
        for (std::size_t j = 1; j < endB; ++j) {
          const double d = dist2(tipA, fbS[j]);
          if (d < dA2) {
            dA2 = d;
            bestJ = j;
          }
        }
        std::size_t bestI = endA;
        double dB2 = dist2(faS[endA], tipB);
        for (std::size_t i = 1; i < endA; ++i) {
          const double d = dist2(faS[i], tipB);
          if (d < dB2) {
            dB2 = d;
            bestI = i;
          }
        }
        if (dA2 + 1e-12 < dB2) {
          endB = bestJ;
        } else if (dB2 + 1e-12 < dA2) {
          endA = bestI;
        }
        const Point2d ea = faS[endA];
        const Point2d eb = fbS[endB];
        const Point2d ta{.x = ea.x - pa.x, .y = ea.y - pa.y};
        const Point2d tb{.x = eb.x - pb.x, .y = eb.y - pb.y};
        const double lta = fsqrt((ta.x * ta.x) + (ta.y * ta.y));
        const double ltb = fsqrt((tb.x * tb.x) + (tb.y * tb.y));
        const double den = (ta.x * tb.y) - (ta.y * tb.x);
        if (lta >= 1.0 && ltb >= 1.0 && (((ta.x * tb.x) + (ta.y * tb.y)) / (lta * ltb)) > 0.707 &&
            std::abs(den) > 1e-9) {
          const double dpx = pb.x - pa.x;
          const double dpy = pb.y - pa.y;
          const double s = ((dpx * tb.y) - (dpy * tb.x)) / den;
          const double t = ((dpx * ta.y) - (dpy * ta.x)) / den;
          const double dEnd2 = dist2(ea, eb);
          if (s > 0.0 && t > 0.0 && dEnd2 < (0.75 * dAb2) && dEnd2 <= 6.25 &&
              inStrokeCoreSeg(free, h8, lab0, w, h, ridgeH, true, ea, eb)) {
            std::vector<Point2d> joined;
            joined.reserve(endA + endB);
            for (std::size_t i = 1; i <= endA; ++i) {
              joined.push_back(faS[i]);
            }
            for (std::size_t j = endB; j >= 1; --j) {
              joined.push_back(fbS[j]);
            }
            return joined;
          }
        }
      }
    }
  }
  return std::nullopt;
}

double signedArea2(std::span<const Point2d> pts) noexcept {
  if (pts.size() < 3) {
    return 0.0;
  }
  const double x0 = pts[0].x;
  const double y0 = pts[0].y;
  double area2 = 0.0;
  for (std::size_t i = 0; i < pts.size(); ++i) {
    const Point2d p0 = pts[i];
    const Point2d p1 = pts[(i + 1) % pts.size()];
    area2 += ((p0.x - x0) * (p1.y - y0)) - ((p1.x - x0) * (p0.y - y0));
  }
  return area2;
}

void guardBoundedHoleLoop(std::span<const Point2d> corners, std::int32_t w, std::int32_t h,
                          std::vector<Point2d>& poly) {
  if (corners.size() < 3) {
    return;
  }
  double minX = corners[0].x;
  double maxX = corners[0].x;
  double minY = corners[0].y;
  double maxY = corners[0].y;
  for (const Point2d p : corners) {
    minX = std::min(minX, p.x);
    maxX = std::max(maxX, p.x);
    minY = std::min(minY, p.y);
    maxY = std::max(maxY, p.y);
  }
  if ((maxX - minX) > (2.0 * kMostReach) || (maxY - minY) > (2.0 * kMostReach) || minX <= 0.0 ||
      maxX >= static_cast<double>(w - 1) || minY <= 0.0 || maxY >= static_cast<double>(h - 1)) {
    return;
  }
  const double cArea2 = signedArea2(corners);
  if (cArea2 >= 0.0) {
    return;
  }
  const double pArea2 = signedArea2(poly);
  if (poly.size() < 3 || pArea2 >= -0.5 || std::abs(pArea2) < (0.25 * std::abs(cArea2))) {
    poly.assign(corners.begin(), corners.end());
  }
}

struct GapWalk {
  std::vector<Point2d> before;
  std::vector<Point2d> after;
  bool linA = false;
  bool linB = false;
};

std::size_t walkGapSide(std::span<const Point2d> pts, std::span<const std::uint8_t> ptsNoisy,
                        std::size_t startIdx, std::int32_t dir, std::vector<Point2d>& out) {
  const std::size_t m = pts.size();
  const Point2d anchor = pts[startIdx];
  out.push_back(anchor);
  std::size_t noiseCnt = ptsNoisy[startIdx] != 0 ? std::size_t{1} : std::size_t{0};
  std::size_t idx = startIdx;
  while (out.size() < kFitPoints && out.size() < m) {
    idx = dir < 0 ? ((idx + m - 1) % m) : ((idx + 1) % m);
    const Point2d q = pts[idx];
    const Point2d ref = dir < 0 ? out.front() : out.back();
    if (dist2(q, ref) > kJoined2 || std::abs(q.x - anchor.x) > kMaxFitPx ||
        std::abs(q.y - anchor.y) > kMaxFitPx) {
      break;
    }
    if (dir < 0) {
      out.insert(out.begin(), q);
    } else {
      out.push_back(q);
    }
    noiseCnt += ptsNoisy[idx] != 0 ? std::size_t{1} : std::size_t{0};
  }
  return noiseCnt;
}

bool isCornerTurnBetween(std::span<const Point2d> before, std::span<const Point2d> after) noexcept {
  if (before.size() < 2 || after.size() < 2) {
    return true;
  }
  const double dax = before.back().x - before.front().x;
  const double day = before.back().y - before.front().y;
  const double dbx = after.back().x - after.front().x;
  const double dby = after.back().y - after.front().y;
  const double naD = fsqrt((dax * dax) + (day * day));
  const double nbD = fsqrt((dbx * dbx) + (dby * dby));
  return !(naD > 1e-6 && nbD > 1e-6 && (((dax * dbx) + (day * dby)) / (naD * nbD)) > 0.5);
}

GapWalk buildGapWalk(std::span<const Point2d> pts, std::span<const std::uint8_t> ptsNoisy,
                     std::size_t k) {
  GapWalk gw;
  const std::size_t noiseA = walkGapSide(pts, ptsNoisy, k, -1, gw.before);
  const std::size_t noiseB = walkGapSide(pts, ptsNoisy, (k + 1) % pts.size(), 1, gw.after);
  const bool isCornerTurn = isCornerTurnBetween(gw.before, gw.after);
  gw.linA = isCornerTurn && ((noiseA * 2) >= gw.before.size());
  gw.linB = isCornerTurn && ((noiseB * 2) >= gw.after.size());
  return gw;
}

bool isEdgeWithinReach(std::span<const Point2d> edge, Point2d a, Point2d b) noexcept {
  if (dist2(a, b) > kMostReach * kMostReach) {
    return false;
  }
  for (const Point2d ep : edge) {
    const double da = std::max(std::abs(ep.x - a.x), std::abs(ep.y - a.y));
    const double db = std::max(std::abs(ep.x - b.x), std::abs(ep.y - b.y));
    if (da > kMostReach && db > kMostReach) {
      return false;
    }
  }
  return true;
}

void spliceEdgeFallback(std::span<const std::uint8_t> beside, std::span<const std::uint8_t> h8,
                        std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                        const GapWalk& gw, std::span<const Point2d> edge, bool multiPt, Point2d a,
                        Point2d b, std::vector<Point2d>& poly) {
  const std::size_t nEdge = edge.size();
  const double spliceR = kMostReach + 1.0;
  std::size_t prefEnd = 1;
  while (prefEnd < nEdge &&
         std::max(std::abs(edge[prefEnd].x - a.x), std::abs(edge[prefEnd].y - a.y)) <= spliceR) {
    ++prefEnd;
  }
  std::size_t suffStart = nEdge - 1;
  while (suffStart > 0 && std::max(std::abs(edge[suffStart - 1].x - b.x),
                                   std::abs(edge[suffStart - 1].y - b.y)) <= spliceR) {
    --suffStart;
  }

  auto closestInRange = [&](Point2d q, std::size_t lo, std::size_t hi) noexcept
      -> std::pair<std::size_t, double> {
    std::size_t bestIdx = lo;
    double bestD2 = dist2(edge[lo], q);
    for (std::size_t t = lo + 1; t < hi; ++t) {
      const double d = dist2(edge[t], q);
      if (d < bestD2) {
        bestD2 = d;
        bestIdx = t;
      }
    }
    return {bestIdx, bestD2};
  };

  std::vector<Point2d> onA;
  std::vector<Point2d> onB;
  if (multiPt) {
    const double ridgeH = localGapRidgeH8(h8, w, h, gw.before, gw.after);
    const std::vector<Point2d> fa =
        followCurveCore(beside, h8, lab0, w, h, ridgeH, false, gw.before, gw.linA);
    for (std::size_t i = 1; i < fa.size(); ++i) {
      // Stop if the fallback ray strays off the raw gap edge (> 1.5 px away from edge prefix).
      if (closestInRange(fa[i], 0, prefEnd).second > 2.25) {
        break;
      }
      onA.push_back(fa[i]);
    }
    std::vector<Point2d> afterRev(gw.after.rbegin(), gw.after.rend());
    const std::vector<Point2d> fb =
        followCurveCore(beside, h8, lab0, w, h, ridgeH, false, afterRev, gw.linB);
    for (std::size_t i = 1; i < fb.size(); ++i) {
      if (closestInRange(fb[i], suffStart, nEdge).second > 2.25) {
        break;
      }
      onB.push_back(fb[i]);
    }
    // If the two trimmed fallback rays cross inside the gap, join cleanly at their crossing.
    if (!onA.empty() && !onB.empty()) {
      std::vector<Point2d> paPath;
      paPath.reserve(onA.size() + 1);
      paPath.push_back(a);
      paPath.insert(paPath.end(), onA.begin(), onA.end());
      std::vector<Point2d> pbPath;
      pbPath.reserve(onB.size() + 1);
      pbPath.push_back(b);
      pbPath.insert(pbPath.end(), onB.begin(), onB.end());
      const PolyCross hit = findEarliestCross(paPath, pbPath);
      if (hit.found) {
        for (std::size_t i = 1; i <= hit.idxA; ++i) {
          poly.push_back(paPath[i]);
        }
        poly.push_back(hit.pt);
        for (std::size_t j = hit.idxB; j >= 1; --j) {
          poly.push_back(pbPath[j]);
        }
        return;
      }
    }
  }

  auto curIa = [&]() noexcept {
    return closestInRange(!onA.empty() ? onA.back() : a, 0, prefEnd).first;
  };
  auto curIb = [&]() noexcept {
    return closestInRange(!onB.empty() ? onB.back() : b, suffStart, nEdge).first;
  };
  std::size_t ia = curIa();
  std::size_t ib = curIb();
  // Prevent self-intersecting backward Z-jumps when onA and onB pass each other along edge.
  while (ia > ib && (!onA.empty() || !onB.empty())) {
    const std::size_t progA = ia;
    const std::size_t progB = (nEdge - 1) - ib;
    if (!onA.empty() && (onB.empty() || progA > progB ||
                         (progA == progB && onA.size() > onB.size()))) {
      onA.pop_back();
      ia = curIa();
    } else if (!onB.empty() && (onA.empty() || progB > progA ||
                                (progA == progB && onB.size() > onA.size()))) {
      onB.pop_back();
      ib = curIb();
    } else {
      onA.pop_back();
      onB.pop_back();
      ia = curIa();
      ib = curIb();
    }
  }

  poly.insert(poly.end(), onA.begin(), onA.end());
  if (ia <= ib) {
    poly.insert(poly.end(), edge.begin() + static_cast<std::ptrdiff_t>(ia),
                edge.begin() + static_cast<std::ptrdiff_t>(ib + 1));
  }
  poly.insert(poly.end(), onB.rbegin(), onB.rend());
}

std::int32_t mergeSectionIds(std::int32_t id0, std::int32_t id1) noexcept {
  if (id0 == id1 || id1 == -1) {
    return id0;
  }
  return id0 == -1 ? id1 : -1;
}

std::pair<std::int32_t, double> lookupLoopStepSection(const LoopStep& st,
                                                      std::span<const std::int32_t> colOf,
                                                      std::span<const std::int32_t> rowOf,
                                                      std::int32_t w, std::int32_t h) noexcept {
  if (st.side == 0 || st.side == 2) {
    const std::int32_t other = st.side == 0 ? (st.y - 1) : (st.y + 1);
    const std::int32_t id0 = colOf[idx2d(st.x, st.y, w)];
    const std::int32_t id1 = (other >= 0 && other < h) ? colOf[idx2d(st.x, other, w)] : -1;
    return {mergeSectionIds(id0, id1), 0.5 * static_cast<double>(st.y + other)};
  }
  const std::int32_t other = st.side == 1 ? (st.x + 1) : (st.x - 1);
  const std::int32_t id0 = rowOf[idx2d(st.x, st.y, w)];
  const std::int32_t id1 = (other >= 0 && other < w) ? rowOf[idx2d(other, st.y, w)] : -1;
  return {mergeSectionIds(id0, id1), 0.5 * static_cast<double>(st.x + other)};
}

void matchLoopStepSection(const LoopStep& st, std::span<const std::int32_t> colOf,
                          std::span<const std::int32_t> rowOf, std::span<const Section> secs,
                          std::int32_t w, std::int32_t h, std::optional<Point2d>& item,
                          std::uint8_t& isNoisy) noexcept {
  const auto [sid, mid] = lookupLoopStepSection(st, colOf, rowOf, w, h);
  if (sid < 0) {
    return;
  }
  const Section& sec = secs[static_cast<std::size_t>(sid)];
  const bool chained = sec.prev >= 0 || sec.next >= 0;
  if (chained && sec.ok && !sec.bent && std::abs(sec.centre - mid) <= 1.0) {
    item = sec.point();
    isNoisy = sec.localMad > 0.02 ? 1 : 0;
  }
}

std::vector<std::size_t> dedupLoopMatches(std::span<const std::optional<Point2d>> items) {
  std::vector<std::pair<std::size_t, Point2d>> rawWhere;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (const auto& pt = items[i]; pt.has_value()) {
      rawWhere.emplace_back(i, *pt);
    }
  }
  std::vector<std::size_t> where;
  for (std::size_t k = 0; k < rawWhere.size(); ++k) {
    const std::size_t prev = (k + rawWhere.size() - 1) % rawWhere.size();
    if (rawWhere.size() == 1 || rawWhere[k].second != rawWhere[prev].second) {
      where.push_back(rawWhere[k].first);
    }
  }
  return where;
}

void appendLoopGap(std::span<const Point2d> corners, std::span<const std::size_t> where,
                   std::span<const Point2d> pts, std::span<const std::uint8_t> ptsNoisy,
                   std::size_t k, std::span<const std::uint8_t> free,
                   std::span<const std::uint8_t> beside, std::span<const std::uint8_t> h8,
                   std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                   std::vector<Point2d>& edge, std::vector<Point2d>& poly) {
  const std::size_t n = corners.size();
  const std::size_t m = where.size();
  const Point2d a = pts[k];
  const Point2d b = pts[(k + 1) % m];
  const GapWalk gw = buildGapWalk(pts, ptsNoisy, k);
  edge.clear();
  std::size_t ei = (where[k] + 1) % n;
  const std::size_t stop = where[(k + 1) % m];
  while (true) {
    edge.push_back(corners[ei]);
    if (ei == stop) {
      break;
    }
    ei = (ei + 1) % n;
  }
  if (m > 1 && isEdgeWithinReach(edge, a, b)) {
    if (const auto closed = closeGap(free, h8, lab0, w, h, gw.before, gw.after, gw.linA, gw.linB)) {
      poly.insert(poly.end(), closed->begin(), closed->end());
      return;
    }
  }
  spliceEdgeFallback(beside, h8, lab0, w, h, gw, edge, m > 1, a, b, poly);
}

bool isDirectLoopJoin(std::span<const Point2d> corners, std::span<const std::size_t> where,
                      std::size_t k, Point2d a, Point2d b) noexcept {
  const std::size_t m = where.size();
  if (m <= 1 || dist2(a, b) > kJoined2) {
    return false;
  }
  const std::size_t n = corners.size();
  const std::size_t stop = where[(k + 1) % m];
  const std::size_t arcLen = (stop + n - where[k]) % n;
  if (m == 2 && arcLen >= (n / 2)) {
    return false;
  }
  std::size_t ei = (where[k] + 1) % n;
  while (true) {
    const Point2d ep = corners[ei];
    const double da = std::max(std::abs(ep.x - a.x), std::abs(ep.y - a.y));
    const double db = std::max(std::abs(ep.x - b.x), std::abs(ep.y - b.y));
    if (da > kMostReach && db > kMostReach) {
      return false;
    }
    if (ei == stop) {
      break;
    }
    ei = (ei + 1) % n;
  }
  return true;
}

std::vector<Point2d> traceSingleLoop(const std::vector<LoopStep>& loop,
                                     std::span<const std::uint8_t> free,
                                     std::span<const std::uint8_t> beside,
                                     std::span<const std::uint8_t> h8,
                                     std::span<const std::int8_t> lab0,
                                     std::span<const std::int32_t> colOf,
                                     std::span<const std::int32_t> rowOf,
                                     std::span<const Section> secs, std::int32_t w,
                                     std::int32_t h) {
  const std::size_t n = loop.size();
  std::vector<Point2d> corners(n);
  std::vector<std::optional<Point2d>> items(n);
  std::vector<std::uint8_t> noisy(n, 0);
  for (std::size_t i = 0; i < n; ++i) {
    corners[i] = Point2d{.x = static_cast<double>(loop[i].vx) - 0.5,
                         .y = static_cast<double>(loop[i].vy) - 0.5};
    matchLoopStepSection(loop[i], colOf, rowOf, secs, w, h, items[i], noisy[i]);
  }
  const std::vector<std::size_t> where = dedupLoopMatches(items);
  if (where.empty()) {
    return corners;
  }
  const std::size_t m = where.size();
  std::vector<Point2d> pts(m);
  std::vector<std::uint8_t> ptsNoisy(m);
  for (std::size_t k = 0; k < m; ++k) {
    pts[k] = *items[where[k]];
    ptsNoisy[k] = noisy[where[k]];
  }
  std::vector<Point2d> poly;
  std::vector<Point2d> edge;
  for (std::size_t k = 0; k < m; ++k) {
    const Point2d a = pts[k];
    const Point2d b = pts[(k + 1) % m];
    poly.push_back(a);
    bool directOk = isDirectLoopJoin(corners, where, k, a, b);
    if (directOk) {
      // Fix 2c: Reject direct short-circuit on acute (< 60 deg) hairpin U-turns so closeGap runs.
      std::vector<Point2d> beforePts;
      std::vector<Point2d> afterPts;
      walkGapSide(pts, ptsNoisy, k, -1, beforePts);
      walkGapSide(pts, ptsNoisy, (k + 1) % m, 1, afterPts);
      if (beforePts.size() >= 3 && afterPts.size() >= 3) {
        const double bax = beforePts.back().x - beforePts.front().x;
        const double bay = beforePts.back().y - beforePts.front().y;
        const double abx = afterPts.back().x - afterPts.front().x;
        const double aby = afterPts.back().y - afterPts.front().y;
        const double la = fsqrt((bax * bax) + (bay * bay));
        const double lb = fsqrt((abx * abx) + (aby * aby));
        if (la > 1e-6 && lb > 1e-6 && (((bax * abx) + (bay * aby)) / (la * lb)) < -0.5) {
          directOk = false;
        }
      }
    }
    if (directOk) {
      continue;
    }
    appendLoopGap(corners, where, pts, ptsNoisy, k, free, beside, h8, lab0, w, h, edge, poly);
  }
  guardBoundedHoleLoop(corners, w, h, poly);
  return poly;
}

bool touchesInside8(std::span<const std::uint8_t> inside, std::int32_t w, std::int32_t h,
                    std::int32_t x, std::int32_t y) noexcept {
  const std::int32_t y0 = std::max(y - 1, 0);
  const std::int32_t y1 = std::min(y + 1, h - 1);
  const std::int32_t x0 = std::max(x - 1, 0);
  const std::int32_t x1 = std::min(x + 1, w - 1);
  for (std::int32_t ny = y0; ny <= y1; ++ny) {
    for (std::int32_t nx = x0; nx <= x1; ++nx) {
      if (inside[idx2d(nx, ny, w)] != 0) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

std::vector<std::vector<Point2d>> tracePolygonsWithScratch(
    std::span<const std::uint8_t> free, std::span<const std::uint8_t> inside,
    std::span<const std::int32_t> colOf, std::span<const std::int32_t> rowOf,
    std::span<const Section> secs, std::int32_t w, std::int32_t h, Stage3Scratch& scratch,
    std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  scratch.beside.assign(n, 0);
  const std::uint8_t* fPtr = free.data();
  std::uint8_t* bPtr = scratch.beside.data();
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
#endif
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    std::int32_t x = 0;
#if defined(__AVX2__)
    for (; x + 32 <= w; x += 32) {
      const __m256i vF = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fPtr + rowOff + x));
      if (_mm256_testz_si256(vF, vF)) {
        continue;
      }
      std::uint32_t m =
          ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vF, vZero)));
      while (m != 0U) {
        const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
        const std::int32_t cx = x + bit;
        if (touchesInside8(inside, w, h, cx, y)) {
          bPtr[rowOff + static_cast<std::size_t>(cx)] = 1;
        }
        m &= m - 1U;
      }
    }
#endif
    for (; x < w; ++x) {
      const std::size_t ci = rowOff + static_cast<std::size_t>(x);
      if (fPtr[ci] != 0 && touchesInside8(inside, w, h, x, y)) {
        bPtr[ci] = 1;
      }
    }
  }
  const std::vector<std::vector<LoopStep>> loops = findLoops(inside, w, h, scratch);
  std::vector<std::vector<Point2d>> polys;
  polys.reserve(loops.size());
  for (const auto& loop : loops) {
    polys.push_back(traceSingleLoop(loop, free, scratch.beside, h8, lab0, colOf, rowOf, secs, w, h));
  }
  return polys;
}

std::vector<std::vector<Point2d>> tracePolygons(std::span<const std::uint8_t> free,
                                                std::span<const std::uint8_t> inside,
                                                std::span<const std::int32_t> colOf,
                                                std::span<const std::int32_t> rowOf,
                                                std::span<const Section> secs, std::int32_t w,
                                                std::int32_t h) {
  Stage3Scratch scratch;
  return tracePolygonsWithScratch(free, inside, colOf, rowOf, secs, w, h, scratch);
}

}  // namespace sf::fill::smart
