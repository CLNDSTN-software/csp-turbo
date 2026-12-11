#include "smart_coverage.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <queue>
#include <span>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "smart_math.hpp"
#include "smart_sections.hpp"
#include "smart_trace_loops.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

bool pinchPixelHasSideLeak(std::int32_t x, std::int32_t y, std::span<const std::uint8_t> inComp,
                           std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
                           std::int32_t w, std::int32_t h, std::int32_t ry, std::int32_t rx,
                           std::int32_t dyI, std::int32_t dxI) noexcept {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDiag = {
      {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  for (const auto& [dy, dx] : kDiag) {
    const std::size_t ni = idx2d(x + dx, y + dy, w);
    if (inComp[ni] != 0 || lab0[ni] != 2) {
      continue;
    }
    const std::int32_t y2 = y + (2 * dy);
    const std::int32_t x2 = x + (2 * dx);
    const bool w1Ext = y2 >= 0 && y2 < h && h8[idx2d(x, y2, w)] == 255;
    const bool w2Ext = x2 >= 0 && x2 < w && h8[idx2d(x2, y, w)] == 255;
    if (w1Ext && w2Ext) {
      return true;
    }
    const bool rootSide =
        y == ry && x == rx &&
        ((dy == dyI && dx == -dxI && w1Ext) || (dy == -dyI && dx == dxI && w2Ext));
    if (rootSide) {
      return true;
    }
  }
  return false;
}

bool pinchHasSideLeak(std::span<const std::pair<std::int32_t, std::int32_t>> comp,
                      std::span<const std::uint8_t> inComp, std::span<const std::uint8_t> h8,
                      std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                      std::int32_t ry, std::int32_t rx, std::int32_t dyI,
                      std::int32_t dxI) noexcept {
  for (const auto& [y, x] : comp) {
    if (pinchPixelHasSideLeak(x, y, inComp, h8, lab0, w, h, ry, rx, dyI, dxI)) {
      return true;
    }
  }
  return false;
}

struct PinchNodeInfo {
  std::int32_t nbCnt = 0;
  std::int32_t lastNbDy = 0;
  std::int32_t lastNbDx = 0;
  std::int32_t iCnt = 0;
  std::int32_t lastIDy = 0;
  std::int32_t lastIDx = 0;
};

PinchNodeInfo inspectPinchNode(std::int32_t x, std::int32_t y, std::span<const std::uint8_t> inComp,
                               std::span<const std::int8_t> lab0, std::int32_t w) noexcept {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDiag = {
      {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  PinchNodeInfo info;
  for (const auto& [dy, dx] : kDiag) {
    const std::size_t ni = idx2d(x + dx, y + dy, w);
    if (inComp[ni] != 0) {
      ++info.nbCnt;
      info.lastNbDy = dy;
      info.lastNbDx = dx;
    }
    if (lab0[ni] == 1) {
      ++info.iCnt;
      info.lastIDy = dy;
      info.lastIDx = dx;
    }
  }
  return info;
}

struct PinchChainEndpoints {
  bool valid = false;
  std::int32_t ry = 0;
  std::int32_t rx = 0;
  std::int32_t dyI = 0;
  std::int32_t dxI = 0;
  std::int32_t ty = 0;
  std::int32_t tx = 0;
  std::int32_t backDy = 0;
  std::int32_t backDx = 0;
};

PinchChainEndpoints analyzePinchChain(std::span<const std::pair<std::int32_t, std::int32_t>> comp,
                                      std::span<const std::uint8_t> inComp,
                                      std::span<const std::int8_t> lab0, std::int32_t w) noexcept {
  PinchChainEndpoints ep;
  std::int32_t rootCount = 0;
  std::int32_t rootNbCnt = 0;
  std::int32_t tipCount = 0;
  for (const auto& [y, x] : comp) {
    const PinchNodeInfo info = inspectPinchNode(x, y, inComp, lab0, w);
    if (info.nbCnt > 2) {
      return ep;
    }
    if (info.iCnt > 0) {
      if (info.iCnt != 1 || rootCount > 0) {
        return ep;
      }
      ++rootCount;
      ep.ry = y;
      ep.rx = x;
      ep.dyI = info.lastIDy;
      ep.dxI = info.lastIDx;
      rootNbCnt = info.nbCnt;
    } else if (info.nbCnt <= 1) {
      ++tipCount;
      ep.ty = y;
      ep.tx = x;
      ep.backDy = info.lastNbDy;
      ep.backDx = info.lastNbDx;
    }
  }
  if (rootCount != 1) {
    return ep;
  }
  if (comp.size() == 1) {
    ep.ty = ep.ry;
    ep.tx = ep.rx;
    ep.backDy = ep.dyI;
    ep.backDx = ep.dxI;
    ep.valid = true;
    return ep;
  }
  ep.valid = rootNbCnt == 1 && tipCount == 1;
  return ep;
}

void evaluatePinchComponent(std::span<const std::pair<std::int32_t, std::int32_t>> comp,
                            std::span<const std::uint8_t> inComp, std::span<const std::uint8_t> h8,
                            std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                            std::span<double> cov) noexcept {
  if (static_cast<std::int32_t>(comp.size()) > kMaxPinchSteps) {
    return;
  }
  const PinchChainEndpoints ep = analyzePinchChain(comp, inComp, lab0, w);
  if (!ep.valid) {
    return;
  }
  const std::int32_t fy = ep.ty - ep.backDy;
  const std::int32_t fx = ep.tx - ep.backDx;
  if (fy < 0 || fy >= h || fx < 0 || fx >= w || h8[idx2d(fx, fy, w)] != 255) {
    return;
  }
  if (pinchHasSideLeak(comp, inComp, h8, lab0, w, h, ep.ry, ep.rx, ep.dyI, ep.dxI)) {
    return;
  }
  for (const auto& [y, x] : comp) {
    cov[idx2d(x, y, w)] = 1.0;
  }
}

bool isCanvasEdgePixel(std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h,
                       CanvasEdges edges) noexcept {
  return (edges.top && y == 0) || (edges.bottom && y == h - 1) || (edges.left && x == 0) ||
         (edges.right && x == w - 1);
}

bool meetsOppositeFloodLabel(std::span<const std::int8_t> labFlood, std::int32_t x, std::int32_t y,
                             std::int32_t w, std::int32_t h, std::int8_t lf) noexcept {
  if (lf != 1 && lf != 2) {
    return false;
  }
  const std::int8_t opp = lf == 1 ? 2 : 1;
  return (y + 1 < h && labFlood[idx2d(x, y + 1, w)] == opp) ||
         (x + 1 < w && labFlood[idx2d(x + 1, y, w)] == opp);
}

bool canUseBinaryEarlyOut(std::span<const std::uint8_t> h8, std::span<const std::int8_t> labFlood,
                          std::int32_t w, std::int32_t h, CanvasEdges edges) noexcept {
  bool hasUnsatAny = false;
  bool hasUnsatLab12 = false;
  bool hasMeet = false;
  bool hasBorderUnsat = false;
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::uint8_t* hRow = h8.data() + rowOff;
    const std::int8_t* fRow = labFlood.data() + rowOff;
    for (std::int32_t x = 0; x < w; ++x) {
      const std::uint8_t hv = hRow[x];
      const bool unsat = hv > 0 && hv < 255;
      const std::int8_t lf = fRow[x];
      if (unsat) {
        hasUnsatAny = true;
        if (lf == 1 || lf == 2) {
          return false;
        }
        if (lf == 1 && isCanvasEdgePixel(x, y, w, h, edges)) {
          return false;
        }
      }
      if (!hasMeet && meetsOppositeFloodLabel(labFlood, x, y, w, h, lf)) {
        hasMeet = true;
        if (hasUnsatAny) {
          return false;
        }
      }
    }
  }
  return !hasUnsatAny || (!hasMeet && !hasBorderUnsat && !hasUnsatLab12);
}

std::vector<std::uint8_t> computeClearOInterior(std::span<const std::uint8_t> h8,
                                                std::span<const std::int8_t> lab0, std::int32_t w,
                                                std::int32_t h) {
  std::vector<std::uint8_t> oInt(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  const auto isClearO = [&](std::int32_t cx, std::int32_t cy) {
    const std::size_t ci = idx2d(cx, cy, w);
    return lab0[ci] == 2 && h8[ci] == 0;
  };
  for (std::int32_t y = 1; y + 1 < h; ++y) {
    for (std::int32_t x = 1; x + 1 < w; ++x) {
      if (isClearO(x, y) && isClearO(x, y - 1) && isClearO(x, y + 1) && isClearO(x - 1, y) &&
          isClearO(x + 1, y)) {
        oInt[idx2d(x, y, w)] = 1;
      }
    }
  }
  return oInt;
}

bool touchesOpenTileBorder(std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h,
                           CanvasEdges edges) noexcept {
  return (!edges.top && y == 0) || (!edges.bottom && y == h - 1) || (!edges.left && x == 0) ||
         (!edges.right && x == w - 1);
}

bool expandEnclosedONeighbors(std::int32_t cx, std::int32_t cy, std::span<const double> cov,
                              std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                              std::vector<std::uint8_t>& visited,
                              std::vector<std::pair<std::int32_t, std::int32_t>>& compPts,
                              std::vector<std::pair<std::int32_t, std::int32_t>>& q) {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDirs = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
  bool ok = true;
  for (const auto& [dy, dx] : kDirs) {
    const std::int32_t ny = cy + dy;
    const std::int32_t nx = cx + dx;
    if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, w);
    if (lab0[ni] != 2) {
      continue;
    }
    if (cov[ni] < 1.0) {
      ok = false;
    } else if (visited[ni] == 0) {
      visited[ni] = 1;
      compPts.emplace_back(ny, nx);
      q.emplace_back(ny, nx);
    }
  }
  return ok;
}

bool floodEnclosedOComponent(std::int32_t sx, std::int32_t sy, std::span<const double> cov,
                             std::span<const std::int8_t> lab0, std::span<const std::uint8_t> oInt,
                             std::int32_t w, std::int32_t h, CanvasEdges edges,
                             std::vector<std::uint8_t>& visited,
                             std::vector<std::pair<std::int32_t, std::int32_t>>& compPts) {
  compPts.clear();
  compPts.emplace_back(sy, sx);
  visited[idx2d(sx, sy, w)] = 1;
  std::vector<std::pair<std::int32_t, std::int32_t>> q;
  q.reserve(64);
  q.emplace_back(sy, sx);
  std::size_t qHead = 0;
  bool okE = true;
  while (qHead < q.size()) {
    const auto [cy, cx] = q[qHead++];
    if (oInt[idx2d(cx, cy, w)] != 0 || touchesOpenTileBorder(cx, cy, w, h, edges)) {
      okE = false;
    }
    if (!expandEnclosedONeighbors(cx, cy, cov, lab0, w, h, visited, compPts, q)) {
      okE = false;
    }
  }
  return okE;
}

bool hasAnyEnclosedOCand(std::span<const double> cov, std::span<const std::int8_t> lab0) noexcept {
  for (std::size_t i = 0; i < cov.size(); ++i) {
    if (lab0[i] == 2 && cov[i] >= 1.0) {
      return true;
    }
  }
  return false;
}

std::vector<std::uint8_t> collectKeptEnclosedO(std::span<const double> cov,
                                               std::span<const std::int8_t> lab0,
                                               std::span<const std::uint8_t> oInt, std::int32_t w,
                                               std::int32_t h, CanvasEdges edges) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::uint8_t> visited(n, 0);
  std::vector<std::uint8_t> keepEncl(n, 0);
  std::vector<std::pair<std::int32_t, std::int32_t>> compPts;
  for (std::int32_t sy = 0; sy < h; ++sy) {
    for (std::int32_t sx = 0; sx < w; ++sx) {
      const std::size_t si = idx2d(sx, sy, w);
      if (lab0[si] != 2 || cov[si] < 1.0 || visited[si] != 0) {
        continue;
      }
      if (floodEnclosedOComponent(sx, sy, cov, lab0, oInt, w, h, edges, visited, compPts)) {
        for (const auto& [py, px] : compPts) {
          keepEncl[idx2d(px, py, w)] = 1;
        }
      }
    }
  }
  return keepEncl;
}

void filterEnclosedOPockets(std::span<double> cov, std::span<const std::uint8_t> h8,
                            std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                            CanvasEdges edges) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  if (!hasAnyEnclosedOCand(cov, lab0)) {
    for (std::size_t i = 0; i < n; ++i) {
      if (lab0[i] == 2) {
        cov[i] = 0.0;
      }
    }
    return;
  }
  const std::vector<std::uint8_t> oInt = computeClearOInterior(h8, lab0, w, h);
  const std::vector<std::uint8_t> keepEncl = collectKeptEnclosedO(cov, lab0, oInt, w, h, edges);
  for (std::size_t i = 0; i < n; ++i) {
    if (lab0[i] == 2) {
      cov[i] = keepEncl[i] != 0 ? 1.0 : 0.0;
    }
  }
}

std::pair<bool, double> resolveSectionLabelCentre(std::span<const Section> secs,
                                                  const Section& s) noexcept {
  if (!s.bent) {
    return {true, s.centre};
  }
  if (s.localMad > 0.02 && s.prev >= 0 && s.next >= 0) {
    const Section& p = secs[static_cast<std::size_t>(s.prev)];
    const Section& n = secs[static_cast<std::size_t>(s.next)];
    if (!p.bent && !n.bent) {
      return {true, 0.5 * (p.centre + n.centre)};
    }
  }
  return {false, s.centre};
}

std::size_t sectionPixelIdx(const Section& s, std::int32_t k, std::int32_t w) noexcept {
  return s.row ? idx2d(k, s.line, w) : idx2d(s.line, k, w);
}

void assignOneSectionToLabels(std::span<const Section> secs, std::size_t idx, std::int32_t w,
                              std::vector<std::int8_t>& lab, std::vector<std::int32_t>& colOf,
                              std::vector<std::int32_t>& rowOf) noexcept {
  const Section& s = secs[idx];
  if (!s.ok) {
    return;
  }
  // Never let an isolated unchained (prev<0 && next<0) oCut section carve a 1-px vertical/horizontal
  // slit into lab; traceSingleLoop ignores unchained sections anyway, and genuine dividers chain.
  if (s.hasOCut && s.prev < 0 && s.next < 0) {
    return;
  }
  const auto [assignLab, useCentre] = resolveSectionLabelCentre(secs, s);
  std::vector<std::int32_t>& axisMap = s.row ? rowOf : colOf;
  for (std::int32_t k = s.lo; k <= s.hi; ++k) {
    const std::size_t pi = sectionPixelIdx(s, k, w);
    axisMap[pi] = static_cast<std::int32_t>(idx);
    if (assignLab) {
      const bool isIn = s.side > 0 ? (static_cast<double>(k) >= useCentre)
                                   : (static_cast<double>(k) <= useCentre);
      lab[pi] = isIn ? 1 : 2;
    }
  }
  if (!s.hasOCut) {
    return;
  }
  for (std::int32_t k = s.oCutLo; k <= s.oCutHi; ++k) {
    lab[sectionPixelIdx(s, k, w)] = 2;
  }
}

void assignSectionsToLabels(std::span<const Section> secs, std::int32_t w,
                            std::vector<std::int8_t>& lab, std::vector<std::int32_t>& colOf,
                            std::vector<std::int32_t>& rowOf) noexcept {
  for (std::size_t i = 0; i < secs.size(); ++i) {
    assignOneSectionToLabels(secs, i, w, lab, colOf, rowOf);
  }
}

void edgeQ28SpanRow(std::int64_t* row, std::int32_t stride, double x, double xnext, double d,
                    std::int64_t dInt) noexcept {
  if (!std::isfinite(x) || !std::isfinite(xnext)) {
    return;
  }
  const double xMax = static_cast<double>(stride - 2);
  x = clampDouble(x, 0.0, xMax);
  xnext = clampDouble(xnext, 0.0, xMax);
  const double xa = x < xnext ? x : xnext;
  const double xb = x < xnext ? xnext : x;
  const double xaf = std::floor(xa);
  const auto xai = static_cast<std::int32_t>(xaf);
  const double xbc = std::ceil(xb);
  const auto xbi = static_cast<std::int32_t>(xbc);
  if (xai < 0 || xbi >= stride || xai + 1 >= stride) {
    return;
  }
  if (xbi <= xai + 1) {
    const double xmf = (0.5 * (x + xnext)) - xaf;
    const std::int64_t q1 = roundEven(d * xmf);
    row[xai] += dInt - q1;
    row[xai + 1] += q1;
  } else {
    const double s = 1.0 / (xb - xa);
    const double x0f = xa - xaf;
    const double a0 = 0.5 * s * (1.0 - x0f) * (1.0 - x0f);
    const double x1f = xb - xbc + 1.0;
    const double am = 0.5 * s * x1f * x1f;
    const std::int64_t q0 = roundEven(d * a0);
    const std::int64_t qm = roundEven(d * am);
    row[xai] += q0;
    if (xbi == xai + 2) {
      row[xai + 1] += dInt - q0 - qm;
    } else {
      const double a1 = s * (1.5 - x0f);
      const std::int64_t q1 = roundEven(d * (a1 - a0));
      row[xai + 1] += q1;
      const std::int64_t ds = roundEven(d * s);
      const auto nMid = static_cast<std::int64_t>(xbi - xai - 3);
      for (std::int32_t xi = xai + 2; xi < xbi - 1; ++xi) {
        row[xi] += ds;
      }
      row[xbi - 1] += dInt - q0 - q1 - (ds * nMid) - qm;
    }
    row[xbi] += qm;
  }
}

bool hasAnyPinchedPixel(std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
                        std::int32_t w, std::int32_t h) noexcept {
  const std::uint8_t* hPtr = h8.data();
  const std::int8_t* lPtr = lab0.data();
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  const __m256i vTwo = _mm256_set1_epi8(2);
  const __m256i v255 = _mm256_set1_epi8(static_cast<char>(0xFF));
#endif
  for (std::int32_t y = 1; y + 1 < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::uint8_t* curH = hPtr + rowOff;
    const std::int8_t* curL = lPtr + rowOff;
    std::int32_t x = 1;
#if defined(__AVX2__)
    const std::uint8_t* upH = curH - w;
    const std::uint8_t* dnH = curH + w;
    for (; x + 32 < w; x += 32) {
      const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curH + x));
      const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(curL + x));
      const __m256i vC = _mm256_and_si256(_mm256_cmpeq_epi8(vH, vZero), _mm256_cmpeq_epi8(vL, vTwo));
      if (_mm256_testz_si256(vC, vC)) {
        continue;
      }
      const __m256i vU = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(upH + x)), v255);
      const __m256i vD = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(dnH + x)), v255);
      const __m256i vLf = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(curH + x - 1)), v255);
      const __m256i vRt = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(curH + x + 1)), v255);
      const __m256i vHit =
          _mm256_and_si256(vC, _mm256_and_si256(_mm256_and_si256(vU, vD), _mm256_and_si256(vLf, vRt)));
      if (!_mm256_testz_si256(vHit, vHit)) {
        return true;
      }
    }
#endif
    for (; x + 1 < w; ++x) {
      if (curH[x] == 0 && curL[x] == 2 && curH[x - w] == 255 && curH[x + w] == 255 &&
          curH[x - 1] == 255 && curH[x + 1] == 255) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::uint8_t> detectPinchedPixels(std::span<const std::uint8_t> h8,
                                              std::span<const std::int8_t> lab0, std::int32_t w,
                                              std::int32_t h, bool& anyPin) {
  anyPin = hasAnyPinchedPixel(h8, lab0, w, h);
  if (!anyPin) {
    return {};
  }
  std::vector<std::uint8_t> pin(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  for (std::int32_t y = 1; y + 1 < h; ++y) {
    for (std::int32_t x = 1; x + 1 < w; ++x) {
      const std::size_t i = idx2d(x, y, w);
      if (h8[i] == 0 && lab0[i] == 2 && h8[idx2d(x, y - 1, w)] == 255 &&
          h8[idx2d(x, y + 1, w)] == 255 && h8[idx2d(x - 1, y, w)] == 255 &&
          h8[idx2d(x + 1, y, w)] == 255) {
        pin[i] = 1;
      }
    }
  }
  return pin;
}

void collectPinchComponent(std::int32_t x0, std::int32_t y0, std::span<const std::uint8_t> pin,
                           std::int32_t w, std::vector<std::uint8_t>& seen,
                           std::vector<std::uint8_t>& inComp,
                           std::vector<std::pair<std::int32_t, std::int32_t>>& comp,
                           std::vector<std::pair<std::int32_t, std::int32_t>>& stack) {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDiag = {
      {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  comp.clear();
  stack.clear();
  stack.emplace_back(y0, x0);
  seen[idx2d(x0, y0, w)] = 1;
  while (!stack.empty()) {
    const auto [y, x] = stack.back();
    stack.pop_back();
    comp.emplace_back(y, x);
    inComp[idx2d(x, y, w)] = 1;
    for (const auto& [dy, dx] : kDiag) {
      const std::size_t ni = idx2d(x + dx, y + dy, w);
      if (pin[ni] != 0 && seen[ni] == 0) {
        seen[ni] = 1;
        stack.emplace_back(y + dy, x + dx);
      }
    }
  }
}

struct Stage3Bounds {
  std::int32_t minY = 0;
  std::int32_t maxY = -1;
  std::int32_t minX = 0;
  std::int32_t maxX = -1;
  bool allLab0One = true;
};

Stage3Bounds scanStage3Bounds(std::span<const std::int8_t> lab0,
                              std::span<const std::int8_t> labFlood, std::int32_t w,
                              std::int32_t h) noexcept {
  Stage3Bounds b{.minY = h, .maxY = -1, .minX = w, .maxX = -1, .allLab0One = true};
  for (std::int32_t y = 0; y < h; ++y) {
    for (std::int32_t x = 0; x < w; ++x) {
      const std::size_t i = idx2d(x, y, w);
      b.allLab0One = b.allLab0One && lab0[i] == 1;
      if (labFlood[i] == 1) {
        b.minY = std::min(b.minY, y);
        b.maxY = std::max(b.maxY, y);
        b.minX = std::min(b.minX, x);
        b.maxX = std::max(b.maxX, x);
      }
    }
  }
  return b;
}

void offsetCroppedSections(std::vector<Section>& secs, std::int32_t bx0,
                           std::int32_t by0) noexcept {
  for (Section& s : secs) {
    const std::int32_t dLine = s.row ? by0 : bx0;
    const std::int32_t dAxis = s.row ? bx0 : by0;
    s.line += dLine;
    s.lo += dAxis;
    s.hi += dAxis;
    s.centre += static_cast<double>(dAxis);
    s.rawCentre += static_cast<double>(dAxis);
    if (s.hasOCut) {
      s.oCutLo += dAxis;
      s.oCutHi += dAxis;
    }
  }
}

CoverageStage3Result runCroppedStage3(std::span<const std::uint8_t> h8,
                                      std::span<const std::int8_t> lab0,
                                      std::span<const std::int8_t> labFlood, std::int32_t width,
                                      std::int32_t height, std::int32_t bx0, std::int32_t by0,
                                      std::int32_t bx1, std::int32_t by1, CanvasEdges edges) {
  const std::int32_t sw = bx1 - bx0;
  const std::int32_t sh = by1 - by0;
  const std::size_t sn = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
  std::vector<std::uint8_t> subH8(sn);
  std::vector<std::int8_t> subLab0(sn);
  std::vector<std::int8_t> subLabFl(sn);
  for (std::int32_t y = 0; y < sh; ++y) {
    for (std::int32_t x = 0; x < sw; ++x) {
      const std::size_t src = idx2d(bx0 + x, by0 + y, width);
      const std::size_t dst = idx2d(x, y, sw);
      subH8[dst] = h8[src];
      subLab0[dst] = lab0[src];
      subLabFl[dst] = labFlood[src];
    }
  }
  const CanvasEdges subEdges{.top = edges.top && (by0 == 0),
                             .bottom = edges.bottom && (by1 == height),
                             .left = edges.left && (bx0 == 0),
                             .right = edges.right && (bx1 == width)};
  CoverageStage3Result sub = computeCoverageStage3(subH8, subLab0, subLabFl, sw, sh, subEdges);
  CoverageStage3Result res;
  res.coverage.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0);
  for (std::int32_t y = 0; y < sh; ++y) {
    for (std::int32_t x = 0; x < sw; ++x) {
      res.coverage[idx2d(bx0 + x, by0 + y, width)] = sub.coverage[idx2d(x, y, sw)];
    }
  }
  offsetCroppedSections(sub.secs, bx0, by0);
  res.secs = std::move(sub.secs);
  return res;
}

void finalizeStage3Coverage(std::span<double> cov, std::span<const std::uint8_t> h8,
                            std::span<const std::int8_t> lab0, std::int32_t width,
                            std::int32_t height, CanvasEdges edges) {
  const std::size_t n = cov.size();
  double* cPtr = cov.data();
  const std::int8_t* lPtr = lab0.data();
  const std::uint8_t* hPtr = h8.data();
  bool anyEnclOCand = false;
  for (std::size_t i = 0; i < n; ++i) {
    double c = cPtr[i];
    if (c < 1e-6) {
      c = 0.0;
    } else if (c > 1.0 - 1e-6) {
      c = 1.0;
    }
    const std::int8_t l = lPtr[i];
    if (l == 1) {
      c = 1.0;
    } else if (l == 2) {
      if (c >= 1.0) {
        anyEnclOCand = true;
      } else {
        c = 0.0;
      }
    }
    cPtr[i] = c;
  }
  if (anyEnclOCand) {
    const std::vector<std::uint8_t> oInt = computeClearOInterior(h8, lab0, width, height);
    const std::vector<std::uint8_t> keepEncl =
        collectKeptEnclosedO(cov, lab0, oInt, width, height, edges);
    for (std::size_t i = 0; i < n; ++i) {
      if (lPtr[i] == 2) {
        cPtr[i] = keepEncl[i] != 0 ? 1.0 : 0.0;
      }
    }
  }
  for (std::size_t i = 0; i < n; ++i) {
    if (hPtr[i] == 255) {
      cPtr[i] = 0.0;
    }
  }
  absorbPinchedCorners(cov, h8, lab0, width, height);
}

bool validEdgeQ28Inputs(std::span<const std::int64_t> acc, std::int32_t stride, std::int32_t rows,
                        double x0, double y0, double x1, double y1) noexcept {
  if (stride < 2 || rows <= 0 || y0 == y1) {
    return false;
  }
  if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
    return false;
  }
  return acc.size() >= static_cast<std::size_t>(rows) * static_cast<std::size_t>(stride);
}

}  // namespace

void edgeQ28(std::span<std::int64_t> acc, std::int32_t stride, std::int32_t rows, double x0,
             double y0, double x1, double y1) noexcept {
  if (!validEdgeQ28Inputs(acc, stride, rows, x0, y0, x1, y1)) {
    return;
  }
  double sign = 1.0;
  if (y0 > y1) {
    sign = -1.0;
    std::swap(x0, x1);
    std::swap(y0, y1);
  }
  const double dxdy = (x1 - x0) / (y1 - y0);
  const double rowsD = static_cast<double>(rows);
  if (!std::isfinite(dxdy) || y1 <= 0.0 || y0 >= rowsD) {
    return;
  }
  const double y0Clip = std::max(y0, 0.0);
  const double y1Clip = std::min(y1, rowsD);
  const auto yStart = static_cast<std::int32_t>(std::floor(y0Clip));
  const auto yEnd = std::min(rows, static_cast<std::int32_t>(std::ceil(y1Clip)));
  if (yStart >= yEnd) {
    return;
  }
  const double xMax = static_cast<double>(stride - 2);
  double x = x0 + (dxdy * (std::max(static_cast<double>(yStart), y0) - y0));
  if (!std::isfinite(x)) {
    return;
  }
  const auto scale = static_cast<double>(kPolyScale);
  for (std::int32_t y = yStart; y < yEnd; ++y) {
    const double dy =
        std::min(static_cast<double>(y) + 1.0, y1) - std::max(static_cast<double>(y), y0);
    const double xnext = x + (dxdy * dy);
    if (!std::isfinite(xnext)) {
      return;
    }
    const double d = dy * sign * scale;
    std::int64_t* row =
        acc.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(stride));
    edgeQ28SpanRow(row, stride, clampDouble(x, 0.0, xMax), clampDouble(xnext, 0.0, xMax), d,
                   roundEven(d));
    x = xnext;
  }
}

void polygonCoverageQ28Into(std::span<const std::vector<Point2d>> polys, std::int32_t width,
                            std::int32_t height, Stage3Scratch& scratch) {
  const std::int32_t stride = width + 2;
  const std::size_t accN = static_cast<std::size_t>(height) * static_cast<std::size_t>(stride);
  if (scratch.acc.size() < accN) {
    scratch.acc.assign(accN, 0);
  }
  scratch.touchedRows.assign(static_cast<std::size_t>(height), 0);
  std::int64_t* accPtr = scratch.acc.data();
  std::uint8_t* touched = scratch.touchedRows.data();
  const auto wf = static_cast<double>(width);
  const auto rowsD = static_cast<double>(height);
  for (const auto& poly : polys) {
    const std::size_t n = poly.size();
    for (std::size_t i = 0; i < n; ++i) {
      const Point2d p0 = poly[i];
      const Point2d p1 = poly[(i + 1) % n];
      double y0 = p0.y + 0.5;
      double y1 = p1.y + 0.5;
      if (y0 == y1) {
        continue;
      }
      double loY = y0 < y1 ? y0 : y1;
      double hiY = y0 < y1 ? y1 : y0;
      if (hiY > 0.0 && loY < rowsD) {
        const std::int32_t ys = static_cast<std::int32_t>(std::floor(std::max(loY, 0.0)));
        const std::int32_t ye = std::min(height, static_cast<std::int32_t>(std::ceil(std::min(hiY, rowsD))));
        for (std::int32_t ry = ys; ry < ye; ++ry) {
          if (touched[ry] == 0) {
            touched[ry] = 1;
            std::memset(accPtr + (static_cast<std::size_t>(ry) * static_cast<std::size_t>(stride)),
                        0, static_cast<std::size_t>(stride) * sizeof(std::int64_t));
          }
        }
      }
      edgeQ28(std::span<std::int64_t>(accPtr, accN), stride, height, clampDouble(p0.x + 0.5, 0.0, wf),
              y0, clampDouble(p1.x + 0.5, 0.0, wf), y1);
    }
  }
  const std::size_t covN = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  scratch.cov.assign(covN, 0.0);
  double* covPtr = scratch.cov.data();
  for (std::int32_t y = 0; y < height; ++y) {
    if (touched[y] == 0) {
      continue;
    }
    std::int64_t running = 0;
    const std::int64_t* row =
        accPtr + (static_cast<std::size_t>(y) * static_cast<std::size_t>(stride));
    double* dstRow = covPtr + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width));
    for (std::int32_t x = 0; x < width; ++x) {
      running += row[x];
      dstRow[x] = clampDouble(static_cast<double>(-running) * kPolyInv, 0.0, 1.0);
    }
  }
}

std::vector<double> polygonCoverageQ28(std::span<const std::vector<Point2d>> polys,
                                       std::int32_t width, std::int32_t height) {
  Stage3Scratch scratch;
  polygonCoverageQ28Into(polys, width, height, scratch);
  return std::move(scratch.cov);
}

void absorbPinchedCorners(std::span<double> cov, std::span<const std::uint8_t> h8,
                          std::span<const std::int8_t> lab0, std::int32_t width,
                          std::int32_t height) {
  if (height < 3 || width < 3) {
    return;
  }
  bool anyPin = false;
  const std::vector<std::uint8_t> pin = detectPinchedPixels(h8, lab0, width, height, anyPin);
  if (!anyPin) {
    return;
  }
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  std::vector<std::uint8_t> seen(n, 0);
  std::vector<std::uint8_t> inComp(n, 0);
  std::vector<std::pair<std::int32_t, std::int32_t>> comp;
  std::vector<std::pair<std::int32_t, std::int32_t>> stack;
  for (std::int32_t y0 = 1; y0 + 1 < height; ++y0) {
    for (std::int32_t x0 = 1; x0 + 1 < width; ++x0) {
      const std::size_t si = idx2d(x0, y0, width);
      if (pin[si] == 0 || seen[si] != 0) {
        continue;
      }
      collectPinchComponent(x0, y0, pin, width, seen, inComp, comp, stack);
      evaluatePinchComponent(comp, inComp, h8, lab0, width, height, cov);
      for (const auto& [y, x] : comp) {
        inComp[idx2d(x, y, width)] = 0;
      }
    }
  }
}

void computeCoverageStage3Into(std::span<const std::uint8_t> h8,
                               std::span<const std::int8_t> lab0,
                               std::span<const std::int8_t> labFlood, std::int32_t width,
                               std::int32_t height, CanvasEdges edges, Stage3Scratch& scratch,
                               bool needSecs) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  const Stage3Bounds bounds = scanStage3Bounds(lab0, labFlood, width, height);
  if (bounds.maxY < 0) {
    scratch.cov.assign(n, 0.0);
    if (needSecs) {
      scratch.okSecs.clear();
    }
    return;
  }
  if (bounds.allLab0One) {
    scratch.cov.assign(n, 1.0);
    if (needSecs) {
      scratch.okSecs.clear();
    }
    return;
  }
  const std::int32_t by0 = std::max(bounds.minY - kCovHalo, 0);
  const std::int32_t by1 = std::min(bounds.maxY + kCovHalo + 1, height);
  const std::int32_t bx0 = std::max(bounds.minX - kCovHalo, 0);
  const std::int32_t bx1 = std::min(bounds.maxX + kCovHalo + 1, width);
  if (by0 > 0 || by1 < height || bx0 > 0 || bx1 < width) {
    CoverageStage3Result cropped =
        runCroppedStage3(h8, lab0, labFlood, width, height, bx0, by0, bx1, by1, edges);
    scratch.cov = std::move(cropped.coverage);
    if (needSecs) {
      scratch.okSecs = std::move(cropped.secs);
    }
    return;
  }
  if (canUseBinaryEarlyOut(h8, labFlood, width, height, edges)) {
    scratch.cov.resize(n);
    double* cPtr = scratch.cov.data();
    const std::int8_t* lfPtr = labFlood.data();
    const std::uint8_t* hPtr = h8.data();
    for (std::size_t i = 0; i < n; ++i) {
      cPtr[i] = (lfPtr[i] == 1 && hPtr[i] < 255) ? 1.0 : 0.0;
    }
    absorbPinchedCorners(scratch.cov, h8, lab0, width, height);
    if (needSecs) {
      scratch.okSecs.clear();
    }
    return;
  }
  buildSmoothedSectionsInPlace(h8, lab0, width, height, edges, scratch);
  scratch.lab.assign(labFlood.begin(), labFlood.end());
  scratch.colOf.assign(n, -1);
  scratch.rowOf.assign(n, -1);
  assignSectionsToLabels(scratch.okSecs, width, scratch.lab, scratch.colOf, scratch.rowOf);
  scratch.inside.resize(n);
  const std::int8_t* lPtr = scratch.lab.data();
  std::uint8_t* inPtr = scratch.inside.data();
  for (std::size_t i = 0; i < n; ++i) {
    inPtr[i] = lPtr[i] == 1 ? 1 : 0;
  }
  const std::vector<std::vector<Point2d>> polys = tracePolygonsWithScratch(
      scratch.free, scratch.inside, scratch.colOf, scratch.rowOf, scratch.okSecs, width, height,
      scratch, h8, lab0);
  polygonCoverageQ28Into(polys, width, height, scratch);
  finalizeStage3Coverage(scratch.cov, h8, lab0, width, height, edges);
}

CoverageStage3Result computeCoverageStage3(std::span<const std::uint8_t> h8,
                                           std::span<const std::int8_t> lab0,
                                           std::span<const std::int8_t> labFlood,
                                           std::int32_t width, std::int32_t height,
                                           CanvasEdges edges) {
  Stage3Scratch scratch;
  computeCoverageStage3Into(h8, lab0, labFlood, width, height, edges, scratch, true);
  CoverageStage3Result res;
  res.coverage = std::move(scratch.cov);
  res.secs = std::move(scratch.okSecs);
  return res;
}

SoftBrushCovBox computeSoftBrushCoverage(std::span<const std::uint8_t> h8,
                                         std::span<const std::int8_t> lab0,
                                         std::span<const std::int8_t> labFlood,
                                         std::int32_t width, std::int32_t height) {
  constexpr std::int32_t kMinSoftWallThickness = 18;
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (width <= 2 || height <= 2 || h8.size() != n || lab0.size() != n || labFlood.size() != n) {
    return {};
  }
  const std::uint8_t* hPtr = h8.data();
  const std::int8_t* l0Ptr = lab0.data();
  const std::int8_t* lfPtr = labFlood.data();

  // Step 1: Ultra-fast scan for lab0==0 && 0<h8<255 pixels on a 1<->2 labFlood boundary
  // where BOTH horizontal and vertical translucent runs (with NO h8==255) are >= 12 px thick.
  // D4-symmetric: min(rowLen, colLen) >= 12 rejects all thin/medium strokes at every angle!
  std::vector<std::uint32_t> wideSeeds;
  auto isTranslucentU = [&](std::size_t idx) noexcept -> bool {
    return l0Ptr[idx] == 0 && hPtr[idx] > 0 && hPtr[idx] < 255;
  };
  auto checkSoftThickness = [&](std::int32_t x, std::int32_t y) noexcept -> bool {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    const std::uint8_t hc = hPtr[rowOff + static_cast<std::size_t>(x)];
    // Must sit on a real translucent soft-brush ridge (not a faint noise floor or faint skirt)
    if (hc < 64 || hc >= 255) return false;

    constexpr std::int32_t kScanLim = 48;
    constexpr std::int32_t kMaxSoftStep = 32;
    constexpr std::int32_t kMinSoftRange = 64;

    // Horizontal translucent run through (x, y)
    std::int32_t rLen = 1;
    std::uint8_t rMin = hc, rMax = hc;
    std::int32_t rMaxStep = 0;
    std::uint8_t prev = hc;
    for (std::int32_t lx = x - 1; lx >= 0 && (x - lx) <= kScanLim; --lx) {
      const std::size_t li = rowOff + static_cast<std::size_t>(lx);
      const std::uint8_t v = hPtr[li];
      if (v == 255) return false;
      const std::int32_t st = std::abs(static_cast<std::int32_t>(v) - static_cast<std::int32_t>(prev));
      if (st > rMaxStep) rMaxStep = st;
      if (l0Ptr[li] != 0 || v == 0) {
        if (v < rMin) rMin = v;
        break;
      }
      if (v < rMin) rMin = v;
      if (v > rMax) rMax = v;
      prev = v;
      ++rLen;
    }
    prev = hc;
    for (std::int32_t rx = x + 1; rx < width && (rx - x) <= kScanLim; ++rx) {
      const std::size_t ri = rowOff + static_cast<std::size_t>(rx);
      const std::uint8_t v = hPtr[ri];
      if (v == 255) return false;
      const std::int32_t st = std::abs(static_cast<std::int32_t>(v) - static_cast<std::int32_t>(prev));
      if (st > rMaxStep) rMaxStep = st;
      if (l0Ptr[ri] != 0 || v == 0) {
        if (v < rMin) rMin = v;
        break;
      }
      if (v < rMin) rMin = v;
      if (v > rMax) rMax = v;
      prev = v;
      ++rLen;
    }
    if (rLen < kMinSoftWallThickness || rMaxStep > kMaxSoftStep ||
        (static_cast<std::int32_t>(rMax) - static_cast<std::int32_t>(rMin)) < kMinSoftRange) {
      return false;
    }

    // Vertical translucent run through (x, y) — symmetric with horizontal for exact D4 invariance
    std::int32_t cLen = 1;
    std::uint8_t cMin = hc, cMax = hc;
    std::int32_t cMaxStep = 0;
    prev = hc;
    for (std::int32_t uy = y - 1; uy >= 0 && (y - uy) <= kScanLim; --uy) {
      const std::size_t ui =
          (static_cast<std::size_t>(uy) * static_cast<std::size_t>(width)) +
          static_cast<std::size_t>(x);
      const std::uint8_t v = hPtr[ui];
      if (v == 255) return false;
      const std::int32_t st = std::abs(static_cast<std::int32_t>(v) - static_cast<std::int32_t>(prev));
      if (st > cMaxStep) cMaxStep = st;
      if (l0Ptr[ui] != 0 || v == 0) {
        if (v < cMin) cMin = v;
        break;
      }
      if (v < cMin) cMin = v;
      if (v > cMax) cMax = v;
      prev = v;
      ++cLen;
    }
    prev = hc;
    for (std::int32_t dy = y + 1; dy < height && (dy - y) <= kScanLim; ++dy) {
      const std::size_t di =
          (static_cast<std::size_t>(dy) * static_cast<std::size_t>(width)) +
          static_cast<std::size_t>(x);
      const std::uint8_t v = hPtr[di];
      if (v == 255) return false;
      const std::int32_t st = std::abs(static_cast<std::int32_t>(v) - static_cast<std::int32_t>(prev));
      if (st > cMaxStep) cMaxStep = st;
      if (l0Ptr[di] != 0 || v == 0) {
        if (v < cMin) cMin = v;
        break;
      }
      if (v < cMin) cMin = v;
      if (v > cMax) cMax = v;
      prev = v;
      ++cLen;
    }
    return cLen >= kMinSoftWallThickness && cMaxStep <= kMaxSoftStep &&
           (static_cast<std::int32_t>(cMax) - static_cast<std::int32_t>(cMin)) >= kMinSoftRange;
  };

  for (std::int32_t y = 0; y < height; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    const std::int8_t* l0Row = l0Ptr + rowOff;
    const std::uint8_t* hRow = hPtr + rowOff;
    std::int32_t x = 0;
#if defined(__AVX2__)
    const __m256i vZero = _mm256_setzero_si256();
    const __m256i v63 = _mm256_set1_epi8(63);
    const __m256i v255 = _mm256_set1_epi8(static_cast<char>(0xFF));
    const __m256i vSign = _mm256_set1_epi8(static_cast<char>(0x80));
    const __m256i v63S = _mm256_xor_si256(v63, vSign);
    for (; x + 32 <= width; x += 32) {
      const __m256i vL0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(l0Row + x));
      const __m256i vIsU = _mm256_cmpeq_epi8(vL0, vZero);
      if (_mm256_testz_si256(vIsU, vIsU)) continue;
      const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hRow + x));
      // Unsigned vH >= 64 && vH < 255
      const __m256i vGe64 = _mm256_cmpgt_epi8(_mm256_xor_si256(vH, vSign), v63S);
      const __m256i vCand = _mm256_and_si256(vIsU, _mm256_andnot_si256(_mm256_cmpeq_epi8(vH, v255), vGe64));
      std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vCand));
      while (m != 0U) {
        const std::int32_t cx = x + static_cast<std::int32_t>(std::countr_zero(m));
        const std::size_t ci = rowOff + static_cast<std::size_t>(cx);
        const std::int8_t lf = lfPtr[ci];
        if (lf == 1 || lf == 2) {
          const std::int8_t opp = (lf == 1) ? 2 : 1;
          const bool touchesOpp =
              (cx > 0 && lfPtr[ci - 1] == opp) || (cx + 1 < width && lfPtr[ci + 1] == opp) ||
              (y > 0 && lfPtr[ci - static_cast<std::size_t>(width)] == opp) ||
              (y + 1 < height && lfPtr[ci + static_cast<std::size_t>(width)] == opp);
          if (touchesOpp && checkSoftThickness(cx, y)) {
            wideSeeds.push_back(static_cast<std::uint32_t>(ci));
          }
        }
        m &= m - 1U;
      }
    }
#endif
    for (; x < width; ++x) {
      const std::size_t ci = rowOff + static_cast<std::size_t>(x);
      if (l0Row[x] != 0 || hRow[x] < 64 || hRow[x] == 255) continue;
      const std::int8_t lf = lfPtr[ci];
      if (lf != 1 && lf != 2) continue;
      const std::int8_t opp = (lf == 1) ? 2 : 1;
      const bool touchesOpp =
          (x > 0 && lfPtr[ci - 1] == opp) || (x + 1 < width && lfPtr[ci + 1] == opp) ||
          (y > 0 && lfPtr[ci - static_cast<std::size_t>(width)] == opp) ||
          (y + 1 < height && lfPtr[ci + static_cast<std::size_t>(width)] == opp);
      if (touchesOpp && checkSoftThickness(x, y)) {
        wideSeeds.push_back(static_cast<std::uint32_t>(ci));
      }
    }
  }
  if (wideSeeds.empty()) {
    return {};
  }

  // Step 2: Flood connected translucent soft domain (lab0==0 && 0<h8<255) using a 1-bit bitset
  // (8x smaller than uint8_t[n] -> 1 MB instead of 8.3 MB on 4K!).
  std::vector<std::uint64_t> softDomBits((n + 63u) >> 6, 0u);
  auto testBit = [&](std::uint32_t idx) noexcept -> bool {
    return ((softDomBits[idx >> 6] >> (idx & 63u)) & 1ULL) != 0ULL;
  };
  auto setBit = [&](std::uint32_t idx) noexcept {
    softDomBits[idx >> 6] |= (1ULL << (idx & 63u));
  };
  std::vector<std::uint32_t> domList;
  domList.reserve(wideSeeds.size() * 16);
  for (const std::uint32_t si : wideSeeds) {
    if (!testBit(si)) {
      setBit(si);
      domList.push_back(si);
    }
  }
  const std::uint32_t uw = static_cast<std::uint32_t>(width);
  const std::uint32_t uh = static_cast<std::uint32_t>(height);
  std::int32_t bx0 = width, by0 = height, bx1 = -1, by1 = -1;
  for (std::size_t qh = 0; qh < domList.size(); ++qh) {
    const std::uint32_t ci = domList[qh];
    const std::uint32_t cy = ci / uw;
    const std::uint32_t cx = ci - (cy * uw);
    const std::int32_t icx = static_cast<std::int32_t>(cx);
    const std::int32_t icy = static_cast<std::int32_t>(cy);
    if (icx < bx0) bx0 = icx;
    if (icx > bx1) bx1 = icx;
    if (icy < by0) by0 = icy;
    if (icy > by1) by1 = icy;
    auto tryAdd = [&](std::uint32_t ni) {
      if (!testBit(ni) && isTranslucentU(ni)) {
        setBit(ni);
        domList.push_back(ni);
      }
    };
    if (cx > 0u) tryAdd(ci - 1u);
    if (cx + 1u < uw) tryAdd(ci + 1u);
    if (cy > 0u) tryAdd(ci - uw);
    if (cy + 1u < uh) tryAdd(ci + uw);
  }

  // Step 3: Unweighted Chamfer-29/41 Euclidean Voronoi propagation of nearest ridge peak hPeak
  // from the watershed centerline ridge (labFlood == 2 / lab0 == 2) into the INNER half of the
  // soft stroke (softDom && labFlood == 1):
  // - Every pixel on/outside the centerline ridge (labFlood != 1) is explicitly stamped 0.0f so
  //   ZERO fill can ever bleed outside the soft outline.
  // - Unweighted Euclidean distance guarantees every pixel samples its TRUE nearest ridge peak
  //   (eliminating the hv8^2 Voronoi shortcut shock/crease along smooth soft walls!).
  // - 4 passes of exact Q8 integer D4-symmetric 3x3 smoothing inside (inSoft && !isRidgeSeed)
  //   keep hPeak seamless around variable-pressure corners, and cov = 1 - (h8 / hPeak)^6 keeps
  //   acute tips deeply saturated while feathering smoothly to 0.0 at the ridge centerline!
  constexpr std::uint32_t kInfDist = std::numeric_limits<std::uint32_t>::max();
  constexpr std::uint32_t kMaxSatDist = kInfDist - 1u;
  constexpr std::uint32_t kCardMult = 29u;
  constexpr std::uint32_t kDiagMult = 41u;  // 41/29 = 1.41379 (~0.03% of sqrt(2)), D4-symmetric
  const std::size_t domN = domList.size();
  const std::int32_t dw = bx1 - bx0 + 1;
  const std::int32_t dh = by1 - by0 + 1;
  const std::int32_t pw = dw + 2;  // 1-px zero border on all 4 sides eliminates bounds checks
  const std::int32_t ph = dh + 2;
  const std::size_t pn = static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph);
  std::vector<std::uint8_t> inSoft(pn, 0u);  // 1 = interior soft, 2 = ridge seed (anchored)
  std::vector<std::uint32_t> dist(pn, kInfDist);
  std::vector<std::uint8_t> hPeak(pn, 0u);
  std::vector<std::uint32_t> innerGis;
  std::vector<std::uint64_t> heap;

  SoftBrushCovBox out;
  out.x0 = bx0;
  out.y0 = by0;
  out.w = dw;
  out.h = dh;
  const std::size_t dn = static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh);
  out.cov.assign(dn, -1.0f);

  auto pushHeap = [&](std::uint64_t packed) {
    std::size_t i = heap.size();
    heap.push_back(packed);
    std::uint64_t* hp = heap.data();
    while (i > 0) {
      const std::size_t p = (i - 1) >> 2;
      if (hp[p] <= packed) break;
      hp[i] = hp[p];
      i = p;
    }
    hp[i] = packed;
  };
  auto popHeap = [&]() -> std::uint64_t {
    std::uint64_t* hp = heap.data();
    const std::uint64_t top = hp[0];
    const std::uint64_t last = heap.back();
    heap.pop_back();
    const std::size_t sz = heap.size();
    if (sz > 0) {
      std::size_t i = 0;
      while (true) {
        const std::size_t c0 = (i << 2) + 1;
        if (c0 >= sz) break;
        std::size_t best = c0;
        std::uint64_t bestV = hp[c0];
        const std::size_t cEnd = std::min(c0 + 4, sz);
        for (std::size_t c = c0 + 1; c < cEnd; ++c) {
          if (hp[c] < bestV) {
            bestV = hp[c];
            best = c;
          }
        }
        if (last <= bestV) break;
        hp[i] = bestV;
        i = best;
      }
      hp[i] = last;
    }
    return top;
  };

  innerGis.reserve(domN);
  heap.reserve(domN + 64);
  constexpr std::int32_t kDx8[8] = {-1, 1, 0, 0, -1, 1, -1, 1};
  constexpr std::int32_t kDy8[8] = {0, 0, -1, 1, -1, -1, 1, 1};
  constexpr std::uint32_t kDm8[8] = {kCardMult, kCardMult, kCardMult, kCardMult,
                                     kDiagMult, kDiagMult, kDiagMult, kDiagMult};

  for (std::size_t k = 0; k < domN; ++k) {
    const std::uint32_t ci = domList[k];
    const std::int32_t cy = static_cast<std::int32_t>(ci / uw);
    const std::int32_t cx = static_cast<std::int32_t>(ci - (static_cast<std::uint32_t>(cy) * uw));
    const std::size_t oIdx = idx2d(cx - bx0, cy - by0, dw);
    if (lfPtr[ci] != 1) {
      // On or outside the soft-stroke centerline ridge -> strictly 0.0f (zero exterior bleed!)
      out.cov[oIdx] = 0.0f;
      continue;
    }
    const std::uint32_t gi = static_cast<std::uint32_t>(idx2d(cx - bx0 + 1, cy - by0 + 1, pw));
    const std::uint8_t hv8 = hPtr[ci];
    inSoft[gi] = 1u;
    innerGis.push_back(gi);

    // Seed from 8-adjacent watershed ridge (labFlood == 2) or exterior (lab0 == 2)
    std::uint32_t bestD = kInfDist;
    std::uint8_t bestPeak = 0u;
    for (int d = 0; d < 8; ++d) {
      const std::int32_t nx = cx + kDx8[d];
      const std::int32_t ny = cy + kDy8[d];
      if (nx < 0 || nx >= width || ny < 0 || ny >= height) continue;
      const std::size_t ni =
          (static_cast<std::size_t>(ny) * static_cast<std::size_t>(width)) + static_cast<std::size_t>(nx);
      if (lfPtr[ni] == 2 || l0Ptr[ni] == 2) {
        const std::uint32_t candD = kDm8[d];
        const std::uint8_t pk = std::max(hPtr[ni], hv8);
        if (candD < bestD || (candD == bestD && pk > bestPeak)) {
          bestD = candD;
          bestPeak = pk;
        }
      }
    }
    if (bestD < kInfDist) {
      inSoft[gi] = 2u;  // Ridge seed (anchored during hPeak smoothing)
      dist[gi] = bestD;
      hPeak[gi] = bestPeak;
      pushHeap((static_cast<std::uint64_t>(bestD) << 32) | static_cast<std::uint64_t>(gi));
    }
  }
  if (innerGis.empty() || heap.empty()) {
    return {};
  }

  const std::uint8_t* isPtr = inSoft.data();
  std::uint32_t* dPtr = dist.data();
  std::uint8_t* pkPtr = hPeak.data();
  const std::int32_t dOffs[8] = {-1, 1, -pw, pw, -pw - 1, -pw + 1, pw - 1, pw + 1};

  while (!heap.empty()) {
    const std::uint64_t top = popHeap();
    const std::uint32_t cd = static_cast<std::uint32_t>(top >> 32);
    const std::uint32_t gi = static_cast<std::uint32_t>(top & 0xFFFFFFFFu);
    if (cd > dPtr[gi]) {
      continue;
    }
    const std::uint8_t pk = pkPtr[gi];
    for (int dir = 0; dir < 8; ++dir) {
      const std::uint32_t ngi =
          static_cast<std::uint32_t>(static_cast<std::int32_t>(gi) + dOffs[dir]);
      if (isPtr[ngi] == 0u) continue;
      const std::uint32_t nd =
          (cd >= kMaxSatDist - kDm8[dir]) ? kMaxSatDist : (cd + kDm8[dir]);
      if (nd < dPtr[ngi]) {
        dPtr[ngi] = nd;
        pkPtr[ngi] = pk;
        pushHeap((static_cast<std::uint64_t>(nd) << 32) | static_cast<std::uint64_t>(ngi));
      } else if (nd == dPtr[ngi] && pk > pkPtr[ngi]) {
        pkPtr[ngi] = pk;
      }
    }
  }

  // 4 passes of exact Q8 integer D4-symmetric masked 3x3 smoothing on hPeak inside (inSoft == 1)
  // so pressure transitions along soft walls & overlapping corners never form Voronoi seams!
  std::vector<std::int32_t> pkQ8(pn, 0);
  std::vector<std::int32_t> pkTmp(pn, 0);
  for (const std::uint32_t gi : innerGis) {
    pkQ8[gi] = static_cast<std::int32_t>(pkPtr[gi]) << 8;
  }
  const std::int32_t* qSrc = pkQ8.data();
  std::int32_t* qDst = pkTmp.data();
  for (int pass = 0; pass < 4; ++pass) {
    for (const std::uint32_t gi : innerGis) {
      const std::int32_t cVal = qSrc[gi];
      if (isPtr[gi] == 2u || cVal <= 0) {
        qDst[gi] = cVal;
        continue;
      }
      const std::int32_t giI = static_cast<std::int32_t>(gi);
      const std::int32_t nL = qSrc[giI - 1];
      const std::int32_t nR = qSrc[giI + 1];
      const std::int32_t nU = qSrc[giI - pw];
      const std::int32_t nD = qSrc[giI + pw];
      const std::int32_t nUL = qSrc[giI - pw - 1];
      const std::int32_t nUR = qSrc[giI - pw + 1];
      const std::int32_t nDL = qSrc[giI + pw - 1];
      const std::int32_t nDR = qSrc[giI + pw + 1];
      // Strict D4-symmetric associative integer weights: center=4, cardinal=2, diagonal=1
      const std::int32_t cardSum = ((nL + nR) + (nU + nD)) * 2;
      const std::int32_t diagSum = (nUL + nDR) + (nUR + nDL);
      const std::int32_t cardWt = (((nL > 0) + (nR > 0)) + ((nU > 0) + (nD > 0))) * 2;
      const std::int32_t diagWt = ((nUL > 0) + (nDR > 0)) + ((nUR > 0) + (nDL > 0));
      const std::int32_t totSum = (cVal * 4) + cardSum + diagSum;
      const std::int32_t totWt = 4 + cardWt + diagWt;
      const std::int32_t avg = (totSum + (totWt >> 1)) / totWt;
      const std::int32_t ly = (giI / pw) - 1;
      const std::int32_t lx = (giI - ((ly + 1) * pw)) - 1;
      const std::int32_t minFloor =
          static_cast<std::int32_t>(hPtr[idx2d(bx0 + lx, by0 + ly, width)]) << 8;
      qDst[gi] = std::max(minFloor, avg);
    }
    std::swap(pkQ8, pkTmp);
    qSrc = pkQ8.data();
    qDst = pkTmp.data();
  }

  bool anyValid = false;
  for (std::int32_t ly = 0; ly < dh; ++ly) {
    const std::size_t gRow = static_cast<std::size_t>(ly + 1) * static_cast<std::size_t>(pw) + 1u;
    const std::size_t oRow = static_cast<std::size_t>(ly) * static_cast<std::size_t>(dw);
    const std::size_t hRow = static_cast<std::size_t>(by0 + ly) * static_cast<std::size_t>(width) +
                             static_cast<std::size_t>(bx0);
    for (std::int32_t lx = 0; lx < dw; ++lx) {
      const std::size_t gi = gRow + static_cast<std::size_t>(lx);
      if (isPtr[gi] == 0u) continue;
      if (dPtr[gi] < kInfDist) {
        const std::int32_t pk = qSrc[gi];
        const std::int32_t hvQ8 = static_cast<std::int32_t>(hPtr[hRow + static_cast<std::size_t>(lx)]) << 8;
        if (pk > 0) {
          const double u = std::clamp(static_cast<double>(hvQ8) / static_cast<double>(pk), 0.0, 1.0);
          const double u2 = u * u;
          const double u6 = u2 * u2 * u2;
          out.cov[oRow + static_cast<std::size_t>(lx)] = static_cast<float>(1.0 - u6);
          anyValid = true;
        } else {
          out.cov[oRow + static_cast<std::size_t>(lx)] = 0.0f;
        }
      } else {
        out.cov[oRow + static_cast<std::size_t>(lx)] = 1.0f;
        anyValid = true;
      }
    }
  }
  if (!anyValid) {
    return {};
  }
  return out;
}

}  // namespace sf::fill::smart
