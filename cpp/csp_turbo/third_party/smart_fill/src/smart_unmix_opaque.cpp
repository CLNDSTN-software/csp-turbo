#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "smart_unmix.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

bool hasChangedNeighbor8(std::span<const std::uint8_t> changed, std::int32_t x, std::int32_t y,
                         std::int32_t w, std::int32_t h) noexcept {
  const std::int32_t y0 = std::max(y - 1, 0);
  const std::int32_t y1 = std::min(y + 1, h - 1);
  const std::int32_t x0 = std::max(x - 1, 0);
  const std::int32_t x1 = std::min(x + 1, w - 1);
  for (std::int32_t ny = y0; ny <= y1; ++ny) {
    for (std::int32_t nx = x0; nx <= x1; ++nx) {
      if ((ny != y || nx != x) && changed[idx2d(nx, ny, w)] != 0) {
        return true;
      }
    }
  }
  return false;
}

struct RayPassState {
  std::span<const Vec3i16> diffI;
  std::span<const std::int32_t> dist2I;
  std::span<const std::int32_t> curD;
  std::span<const Vec3i16> curK;
  std::span<const std::uint8_t> changed;
  std::int32_t width = 0;
  std::int32_t height = 0;
  bool checkChanged = false;
};

bool betterRayTie(Vec3i16 cand, Vec3i16 best) noexcept {
  if (cand.x != best.x) {
    return cand.x < best.x;
  }
  if (cand.y != best.y) {
    return cand.y < best.y;
  }
  return cand.z < best.z;
}

bool tryRelaxRayNeighbor(const RayPassState& st, Vec3i16 dp, std::int64_t d2c, std::size_t ni,
                         std::int32_t& bD, std::int32_t& bAl, Vec3i16& bK) noexcept {
  constexpr std::int64_t kSlack = static_cast<std::int64_t>(kLineSlack2);
  const std::int32_t dq = st.curD[ni];
  if (dq <= d2c || dq < bD || (st.checkChanged && st.changed[ni] == 0)) {
    return false;
  }
  const Vec3i16 kq = st.curK[ni];
  if (dq == bD && !betterRayTie(kq, bK)) {
    return false;
  }
  const std::int64_t al = (static_cast<std::int64_t>(dp.x) * kq.x) +
                          (static_cast<std::int64_t>(dp.y) * kq.y) +
                          (static_cast<std::int64_t>(dp.z) * kq.z);
  const std::int64_t dqc = dq;
  if (al <= 0 || ((d2c * dqc) - (al * al)) > (kSlack * dqc)) {
    return false;
  }
  bD = dq;
  bAl = static_cast<std::int32_t>(al);
  bK = kq;
  return true;
}

bool relaxPixelRay(const RayPassState& st, std::int32_t x, std::int32_t y, std::int32_t& bD,
                   std::int32_t& bAl, Vec3i16& bK) noexcept {
  const std::size_t pi = idx2d(x, y, st.width);
  const Vec3i16 dp = st.diffI[pi];
  const std::int64_t d2c = st.dist2I[pi];
  const std::int32_t y0 = std::max(y - 1, 0);
  const std::int32_t y1 = std::min(y + 1, st.height - 1);
  const std::int32_t x0 = std::max(x - 1, 0);
  const std::int32_t x1 = std::min(x + 1, st.width - 1);
  bool improved = false;
  for (std::int32_t ny = y0; ny <= y1; ++ny) {
    for (std::int32_t nx = x0; nx <= x1; ++nx) {
      if (ny == y && nx == x) {
        continue;
      }
      if (tryRelaxRayNeighbor(st, dp, d2c, idx2d(nx, ny, st.width), bD, bAl, bK)) {
        improved = true;
      }
    }
  }
  return improved;
}

OpaqueBase buildOpaqueBase(const ImageView& img, Rgba8 seedPx,
                           std::span<const std::uint8_t> activeMask) {
  OpaqueBase b;
  b.w = img.width;
  b.h = img.height;
  b.n = static_cast<std::size_t>(b.w) * static_cast<std::size_t>(b.h);
  b.diffI.resize(b.n);
  b.dist2I.resize(b.n, 0);
  b.active.assign(b.n, 0);
  const int sr = static_cast<int>(seedPx.r);
  const int sg = static_cast<int>(seedPx.g);
  const int sb = static_cast<int>(seedPx.b);
  const std::uint8_t* amPtr = activeMask.empty() ? nullptr : activeMask.data();
  for (std::int32_t y = 0; y < b.h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(b.w);
    const Rgba8* srcRow = img.data + static_cast<std::size_t>(y) * static_cast<std::size_t>(img.stride);
    Vec3i16* diffRow = b.diffI.data() + rowOff;
    std::int32_t* d2Row = b.dist2I.data() + rowOff;
    std::uint8_t* actRow = b.active.data() + rowOff;
    const std::uint8_t* amRow = amPtr ? (amPtr + rowOff) : nullptr;
    for (std::int32_t x = 0; x < b.w; ++x) {
      const Rgba8 p = srcRow[x];
      if (p.a == 0) {
        b.anyTransparent = true;
        diffRow[x] = Vec3i16{.x = 0, .y = 0, .z = 0};
        d2Row[x] = 0;
        continue;
      }
      const auto dx = static_cast<std::int16_t>(sr - static_cast<int>(p.r));
      const auto dy = static_cast<std::int16_t>(sg - static_cast<int>(p.g));
      const auto dz = static_cast<std::int16_t>(sb - static_cast<int>(p.b));
      diffRow[x] = Vec3i16{.x = dx, .y = dy, .z = dz};
      const std::int32_t d2 = (dx * dx) + (dy * dy) + (dz * dz);
      d2Row[x] = d2;
      if (d2 != 0) {
        b.anyNonZero = true;
        if (amRow == nullptr || amRow[x] != 0) {
          actRow[x] = 1;
          b.anyActive = true;
        }
      }
    }
  }
  if (b.anyNonZero && b.anyActive) {
    b.wideFlat = computeWideFlatMask(img, kFlatCoreRadius, kFlatDilateRadius,
                                     Rgb8{.r = seedPx.r, .g = seedPx.g, .b = seedPx.b});
  } else {
    b.wideFlat.assign(b.n, 0);
  }
  return b;
}

void horizontalBoxRowSum(std::span<const std::uint8_t> mask, std::int32_t w, std::int32_t y,
                         std::int32_t radius, std::vector<std::int16_t>& tmp) noexcept {
  const std::int32_t initEnd = std::min(radius + 1, w);
  std::int32_t sum = 0;
  for (std::int32_t x = 0; x < initEnd; ++x) {
    sum += mask[idx2d(x, y, w)] != 0 ? 1 : 0;
  }
  for (std::int32_t x = 0; x < w; ++x) {
    tmp[idx2d(x, y, w)] = static_cast<std::int16_t>(sum);
    if (x - radius >= 0) {
      sum -= mask[idx2d(x - radius, y, w)] != 0 ? 1 : 0;
    }
    if (x + radius + 1 < w) {
      sum += mask[idx2d(x + radius + 1, y, w)] != 0 ? 1 : 0;
    }
  }
}

void horizontalBoxSum(std::span<const std::uint8_t> mask, std::int32_t w, std::int32_t h,
                      std::int32_t radius, std::vector<std::int16_t>& tmp) {
  for (std::int32_t y = 0; y < h; ++y) {
    horizontalBoxRowSum(mask, w, y, radius, tmp);
  }
}

void verticalBoxSum(std::span<const std::int16_t> tmp, std::int32_t w, std::int32_t h,
                    std::int32_t radius, std::vector<std::int16_t>& out) {
  // Row-major sliding sum (stride-1 inner loop -> cache friendly & SIMD auto-vectorizable)
  std::vector<std::int32_t> colSum(static_cast<std::size_t>(w), 0);
  const std::int32_t initEnd = std::min(radius + 1, h);
  for (std::int32_t y = 0; y < initEnd; ++y) {
    const std::int16_t* row = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    for (std::int32_t x = 0; x < w; ++x) {
      colSum[static_cast<std::size_t>(x)] += row[x];
    }
  }
  for (std::int32_t y = 0; y < h; ++y) {
    std::int16_t* oRow = out.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::int16_t* subRow =
        (y - radius >= 0)
            ? (tmp.data() + static_cast<std::size_t>(y - radius) * static_cast<std::size_t>(w))
            : nullptr;
    const std::int16_t* addRow =
        (y + radius + 1 < h)
            ? (tmp.data() + static_cast<std::size_t>(y + radius + 1) * static_cast<std::size_t>(w))
            : nullptr;
    for (std::int32_t x = 0; x < w; ++x) {
      const std::int32_t s = colSum[static_cast<std::size_t>(x)];
      oRow[x] = static_cast<std::int16_t>(s);
      std::int32_t next = s;
      if (subRow != nullptr) next -= subRow[x];
      if (addRow != nullptr) next += addRow[x];
      colSum[static_cast<std::size_t>(x)] = next;
    }
  }
}

bool pixelLiesOnBkWall(Vec3d dVec, std::span<const Vec3d> bVecs,
                       std::span<const Vec3d> kVecs) noexcept {
  for (const Vec3d& bv : bVecs) {
    const double ibx = bv.x - dVec.x;
    const double iby = bv.y - dVec.y;
    const double ibz = bv.z - dVec.z;
    const double ib2 = (ibx * ibx) + (iby * iby) + (ibz * ibz);
    for (const Vec3d& kv : kVecs) {
      const double kbx = bv.x - kv.x;
      const double kby = bv.y - kv.y;
      const double kbz = bv.z - kv.z;
      const double kb2 = (kbx * kbx) + (kby * kby) + (kbz * kbz);
      if (kb2 < kStrong2) {
        continue;
      }
      const double alBk = (ibx * kbx) + (iby * kby) + (ibz * kbz);
      if (alBk <= 0.0) {
        continue;
      }
      const double tBk = alBk / kb2;
      if (tBk <= 1.02 && (ib2 - (alBk * tBk)) <= kLineSlack2) {
        return true;
      }
    }
  }
  return false;
}

void collectLocalFlatBgVecs(const OpaqueBase& b, std::span<const std::uint8_t> flatBg,
                            std::int32_t x, std::int32_t y, std::vector<EndmemberCand>& cands,
                            std::vector<Vec3d>& bVecsHere) {
  const std::int32_t y0 = std::max(y - kInkWindow, 0);
  const std::int32_t y1 = std::min(y + kInkWindow + 1, b.h);
  const std::int32_t x0 = std::max(x - kInkWindow, 0);
  const std::int32_t x1 = std::min(x + kInkWindow + 1, b.w);
  std::vector<std::tuple<std::int16_t, std::int16_t, std::int16_t>> uniq;
  for (std::int32_t ny = y0; ny < y1; ++ny) {
    for (std::int32_t nx = x0; nx < x1; ++nx) {
      const std::size_t ni = idx2d(nx, ny, b.w);
      if (flatBg[ni] != 0) {
        const Vec3i16 d = b.diffI[ni];
        uniq.emplace_back(d.x, d.y, d.z);
      }
    }
  }
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
  for (const auto& [bx, by, bz] : uniq) {
    const Vec3d v{
        .x = static_cast<double>(bx), .y = static_cast<double>(by), .z = static_cast<double>(bz)};
    cands.push_back(EndmemberCand{.vec = v, .isInk = false});
    bVecsHere.push_back(v);
  }
}

struct PathC1Ink {
  std::vector<double> bestOff2;
  std::vector<double> bestA;
  std::vector<std::uint8_t> matched1Ink;
  std::vector<std::uint8_t> flatBg;
  std::vector<std::uint8_t> bgO;
  bool anyBgO = false;
  bool anyFlatBg = false;
};

void matchPixelToInks(Vec3i16 diff, std::int32_t dist2, std::span<const Vec3d> kVecs,
                      std::span<const double> kNorms, std::size_t i, PathC1Ink& p1,
                      std::vector<double>& bestKn) noexcept {
  const double dx = static_cast<double>(diff.x);
  const double dy = static_cast<double>(diff.y);
  const double dz = static_cast<double>(diff.z);
  const double d2 = static_cast<double>(dist2);
  for (std::size_t ki = 0; ki < kVecs.size(); ++ki) {
    const Vec3d& kv = kVecs[ki];
    const double kn = kNorms[ki];
    const double dk = (kv.x * kv.x) + (kv.y * kv.y) + (kv.z * kv.z);
    const double along = (dx * kv.x) + (dy * kv.y) + (dz * kv.z);
    if (along <= 0.0) {
      continue;
    }
    const double ak = along / dk;
    const double off2 = d2 - (along * ak);
    if (ak > 1.0 + (2.0 / kn) || off2 > kLineSlack2) {
      continue;
    }
    const bool better = p1.matched1Ink[i] == 0 || off2 < p1.bestOff2[i] - 0.5 ||
                        (off2 <= p1.bestOff2[i] + 0.5 && kn > bestKn[i]);
    if (better) {
      p1.bestOff2[i] = off2;
      bestKn[i] = kn;
      p1.bestA[i] = clampDouble(ak, 0.0, 1.0);
      p1.matched1Ink[i] = 1;
    }
  }
}

void classifyPathCPixels(const OpaqueBase& b, std::span<const std::uint8_t> flatAll,
                         PathC1Ink& p1) noexcept {
  for (std::size_t i = 0; i < b.n; ++i) {
    if (b.dist2I[i] == 0) {
      continue;
    }
    const bool isPartial = p1.matched1Ink[i] != 0 && p1.bestA[i] < 0.985 && b.wideFlat[i] == 0;
    const bool isFlatCand = b.wideFlat[i] != 0 || (flatAll[i] != 0 && !isPartial);
    if (isFlatCand && b.dist2I[i] >= static_cast<std::int32_t>(kStrong2)) {
      p1.flatBg[i] = 1;
      p1.anyFlatBg = true;
    }
    if (b.active[i] != 0 && b.wideFlat[i] != 0 && p1.matched1Ink[i] != 0 && p1.bestA[i] < 0.95) {
      p1.bgO[i] = 1;
      p1.anyBgO = true;
    }
    if (b.wideFlat[i] != 0) {
      p1.matched1Ink[i] = 0;
    }
  }
}

PathC1Ink runPathC1InkPass(const ImageView& img, const OpaqueBase& b, std::span<const Vec3d> kVecs,
                           std::span<const double> kNorms,
                           std::span<const std::uint8_t> activeMask) {
  PathC1Ink p1;
  p1.bestOff2.assign(b.n, 1e18);
  p1.bestA.assign(b.n, 0.0);
  p1.matched1Ink.assign(b.n, 0);
  std::vector<double> bestKn(b.n, 0.0);
  const std::vector<std::uint8_t> workMask = activeMask.empty()
                                                 ? std::vector<std::uint8_t>{}
                                                 : dilateBool(activeMask, b.w, b.h, kInkWindow);

  for (std::size_t i = 0; i < b.n; ++i) {
    if (b.dist2I[i] != 0 && (workMask.empty() || workMask[i] != 0)) {
      matchPixelToInks(b.diffI[i], b.dist2I[i], kVecs, kNorms, i, p1, bestKn);
    }
  }

  const std::vector<std::uint8_t> flatAll = computeFlatMask(img, 255);
  p1.flatBg.assign(b.n, 0);
  p1.bgO.assign(b.n, 0);
  classifyPathCPixels(b, flatAll, p1);
  return p1;
}

std::vector<std::uint8_t> buildFallbackWorkMask(const OpaqueBase& b,
                                                std::span<const std::uint8_t> flatBg,
                                                std::span<const std::size_t> fbIdx) {
  std::vector<std::uint8_t> fbWork(b.n, 0);
  for (std::size_t i = 0; i < b.n; ++i) {
    if (b.dist2I[i] > 0 && flatBg[i] == 0) {
      fbWork[i] = 1;
    }
  }
  if (fbIdx.size() * 8 < b.n) {
    std::vector<std::uint8_t> fbSeed(b.n, 0);
    for (const std::size_t i : fbIdx) {
      fbSeed[i] = 1;
    }
    const std::vector<std::uint8_t> dil = dilateBool(fbSeed, b.w, b.h, kInkWindow);
    for (std::size_t i = 0; i < b.n; ++i) {
      fbWork[i] = (fbWork[i] != 0 && dil[i] != 0) ? 1 : 0;
    }
  }
  return fbWork;
}

void runPathCFallback(const OpaqueBase& b, std::span<const std::uint8_t> flatBg,
                      std::span<const std::uint8_t> solvedOrWall, std::int32_t tolerance,
                      UnmixResult& out) {
  std::vector<std::size_t> fbIdx;
  for (std::size_t i = 0; i < b.n; ++i) {
    if (b.active[i] != 0 && solvedOrWall[i] == 0) {
      fbIdx.push_back(i);
    }
  }
  if (fbIdx.empty()) {
    return;
  }
  const std::vector<std::uint8_t> fbWork = buildFallbackWorkMask(b, flatBg, fbIdx);
  const RayPropResult rp = rayProp3x3(b.diffI, b.dist2I, fbWork, b.w, b.h, kInkWindow, flatBg);
  const std::int32_t reach = tolerance > 0 ? toleranceReach(tolerance) : -1;
  for (const std::size_t i : fbIdx) {
    if (rp.bestD[i] > b.dist2I[i]) {
      const double aFb = clampDouble(
          static_cast<double>(rp.bestAlong[i]) / std::max(static_cast<double>(rp.bestD[i]), 1.0),
          0.0, 1.0);
      out.aInkF[i] = aFb;
      out.wF[i] = 1.0 - aFb;
    } else if (reach >= 0 && b.wideFlat[i] == 0 && withinReach(b.diffI[i], reach)) {
      out.aInkF[i] = 0.0;
      out.wF[i] = 1.0;
    } else {
      out.aInkF[i] = 1.0;
      out.wF[i] = 0.0;
    }
  }
}

void applyTwoEndmemberSolution(const PathC1Ink& p1, std::size_t i, bool matched1,
                               const TwoEndmemberSolution& got, UnmixResult& out,
                               std::vector<std::uint8_t>& solvedOrWall) noexcept {
  const double vNonInk = (got.c1.isInk ? 0.0 : got.a1) + (got.c2.isInk ? 0.0 : got.a2);
  if (matched1 && (vNonInk < 0.015 || got.resid2 >= p1.bestOff2[i] - 0.25)) {
    return;
  }
  const double aK = (got.c1.isInk ? got.a1 : 0.0) + (got.c2.isInk ? got.a2 : 0.0);
  out.aInkF[i] = clampDouble(aK, 0.0, 1.0);
  out.wF[i] = clampDouble(1.0 - aK - vNonInk, 0.0, 1.0);
  solvedOrWall[i] = 1;
}

void solvePathCTwoEndmemberPixel(const OpaqueBase& b, const PathC1Ink& p1,
                                 std::span<const Vec3d> kVecs,
                                 std::span<const std::uint8_t> nearFlatBg, std::int32_t x,
                                 std::int32_t y, std::size_t i, bool matched1,
                                 std::vector<EndmemberCand>& cands, std::vector<Vec3d>& bVecsHere,
                                 UnmixResult& out, std::vector<std::uint8_t>& solvedOrWall) {
  cands.clear();
  bVecsHere.clear();
  for (const Vec3d& kv : kVecs) {
    cands.push_back(EndmemberCand{.vec = kv, .isInk = true});
  }
  if (nearFlatBg[i] != 0) {
    collectLocalFlatBgVecs(b, p1.flatBg, x, y, cands, bVecsHere);
  }
  const Vec3d dVec{.x = static_cast<double>(b.diffI[i].x),
                   .y = static_cast<double>(b.diffI[i].y),
                   .z = static_cast<double>(b.diffI[i].z)};
  if (const auto got = twoEndmembersSolve(dVec, cands, true)) {
    applyTwoEndmemberSolution(p1, i, matched1, *got, out, solvedOrWall);
  } else if (!matched1 && pixelLiesOnBkWall(dVec, bVecsHere, kVecs)) {
    out.aInkF[i] = 1.0;
    out.wF[i] = 0.0;
    solvedOrWall[i] = 1;
  }
}

void processPathCPixel(const OpaqueBase& b, const PathC1Ink& p1, std::span<const Vec3d> kVecs,
                       std::span<const std::uint8_t> nearFlatBg, std::int32_t x, std::int32_t y,
                       std::vector<EndmemberCand>& cands, std::vector<Vec3d>& bVecsHere,
                       UnmixResult& out, std::vector<std::uint8_t>& solvedOrWall) {
  const std::size_t i = idx2d(x, y, b.w);
  if (b.active[i] == 0) {
    return;
  }
  const bool matched1 = p1.matched1Ink[i] != 0;
  out.wF[i] = matched1 ? (1.0 - p1.bestA[i]) : 0.0;
  out.aInkF[i] = matched1 ? p1.bestA[i] : 0.0;
  const bool isWall = p1.flatBg[i] != 0 || b.wideFlat[i] != 0;
  solvedOrWall[i] = (matched1 || isWall) ? 1 : 0;
  const bool need2 = !isWall && (nearFlatBg[i] != 0 || (!matched1 && kVecs.size() >= 2));
  if (need2) {
    solvePathCTwoEndmemberPixel(b, p1, kVecs, nearFlatBg, x, y, i, matched1, cands, bVecsHere, out,
                                solvedOrWall);
  }
}

UnmixResult unmixPathC(const ImageView& img, const OpaqueBase& b, std::span<const Vec3d> kVecs,
                       std::span<const std::uint8_t> activeMask, std::int32_t tolerance) {
  UnmixResult out;
  out.width = b.w;
  out.height = b.h;
  out.wF.assign(b.n, 1.0);
  out.aInkF.assign(b.n, 0.0);
  out.h8.assign(b.n, 0);
  if (!b.anyActive) {
    return out;
  }

  std::vector<double> kNorms(kVecs.size());
  for (std::size_t i = 0; i < kVecs.size(); ++i) {
    const Vec3d& kv = kVecs[i];
    kNorms[i] = fsqrt((kv.x * kv.x) + (kv.y * kv.y) + (kv.z * kv.z));
  }
  const PathC1Ink p1 = runPathC1InkPass(img, b, kVecs, kNorms, activeMask);
  const std::vector<std::uint8_t> nearFlatBg = p1.anyFlatBg
                                                   ? dilateBool(p1.flatBg, b.w, b.h, kInkWindow)
                                                   : std::vector<std::uint8_t>(b.n, 0);

  std::vector<std::uint8_t> solvedOrWall(b.n, 0);
  std::vector<EndmemberCand> cands;
  std::vector<Vec3d> bVecsHere;
  for (std::int32_t y = 0; y < b.h; ++y) {
    for (std::int32_t x = 0; x < b.w; ++x) {
      processPathCPixel(b, p1, kVecs, nearFlatBg, x, y, cands, bVecsHere, out, solvedOrWall);
    }
  }

  runPathCFallback(b, p1.flatBg, solvedOrWall, tolerance, out);
  for (std::size_t i = 0; i < b.n; ++i) {
    out.h8[i] = clampByte(roundEven((1.0 - out.wF[i]) * 255.0));
  }
  if (p1.anyBgO) {
    out.bgO = p1.bgO;
  }
  return out;
}

struct PairSolveParams {
  double d2 = 0.0;
  double minShare = 0.0;
  double maxSum = 0.0;
  bool allowZeroShare = false;
};

struct PairEval {
  std::pair<int, double> key;
  TwoEndmemberSolution sol;
};

std::optional<PairEval> evaluateEndmemberPair(const EndmemberCand& ci, const EndmemberCand& cj,
                                              double g11, double g22, double b1, double b2,
                                              const PairSolveParams& p) noexcept {
  const double g12 = (ci.vec.x * cj.vec.x) + (ci.vec.y * cj.vec.y) + (ci.vec.z * cj.vec.z);
  const double det = (g11 * g22) - (g12 * g12);
  if (det <= (kGramSin2Floor * g11 * g22) || det < (kPerpMin2 * g11) || det < (kPerpMin2 * g22)) {
    return std::nullopt;
  }
  const double inv = 1.0 / det;
  const double a1 = ((b1 * g22) - (b2 * g12)) * inv;
  const double a2 = ((b2 * g11) - (b1 * g12)) * inv;
  if (a1 < p.minShare || a2 < p.minShare) {
    return std::nullopt;
  }
  const bool shareBad = p.allowZeroShare ? (std::max(a1, a2) < 0.02 || (a1 + a2) > p.maxSum)
                                         : (std::max(a1, a2) > kShareBound);
  if (shareBad) {
    return std::nullopt;
  }
  const double resid2 = p.d2 - ((a1 * b1) + (a2 * b2));
  if (resid2 > kLineSlack2) {
    return std::nullopt;
  }
  const double absCos = std::abs(g12) / fsqrt(g11 * g22);
  const int hasInk = (ci.isInk || cj.isInk) ? 1 : 0;
  return PairEval{
      .key = {p.allowZeroShare ? -hasInk : 0, absCos},
      .sol = TwoEndmemberSolution{.c1 = ci,
                                  .c2 = cj,
                                  .a1 = std::max(a1, 0.0),
                                  .a2 = std::max(a2, 0.0),
                                  .resid2 = std::max(resid2, 0.0)},
  };
}

struct RayUpdate {
  std::size_t idx;
  std::int32_t d;
  std::int32_t al;
  Vec3i16 k;
};

std::vector<std::uint32_t> collectActiveCoords(std::span<const std::uint8_t> workActive,
                                               std::int32_t width, std::int32_t height) {
  std::vector<std::uint32_t> allActive;
  for (std::int32_t y = 0; y < height; ++y) {
    for (std::int32_t x = 0; x < width; ++x) {
      if (workActive[idx2d(x, y, width)] != 0) {
        allActive.push_back((static_cast<std::uint32_t>(y) << 16U) | static_cast<std::uint32_t>(x));
      }
    }
  }
  return allActive;
}

void collectRayPassUpdates(const RayPassState& st, std::span<const std::uint32_t> allActive,
                           const RayPropResult& out, std::vector<RayUpdate>& updates) {
  updates.clear();
  for (const std::uint32_t packed : allActive) {
    const auto y = static_cast<std::int32_t>(packed >> 16U);
    const auto x = static_cast<std::int32_t>(packed & 0xFFFFU);
    if (st.checkChanged && !hasChangedNeighbor8(st.changed, x, y, st.width, st.height)) {
      continue;
    }
    const std::size_t pi = idx2d(x, y, st.width);
    std::int32_t bD = out.bestD[pi];
    std::int32_t bAl = out.bestAlong[pi];
    Vec3i16 bK = out.bestK[pi];
    if (relaxPixelRay(st, x, y, bD, bAl, bK)) {
      updates.push_back(RayUpdate{pi, bD, bAl, bK});
    }
  }
}

void applyRayUpdates(std::span<const RayUpdate> updates, RayPropResult& out,
                     std::vector<std::int32_t>& curD, std::vector<Vec3i16>& curK,
                     std::vector<std::uint8_t>& nextChanged) {
  std::fill(nextChanged.begin(), nextChanged.end(), std::uint8_t{0});
  for (const RayUpdate& u : updates) {
    out.bestD[u.idx] = u.d;
    out.bestAlong[u.idx] = u.al;
    out.bestK[u.idx] = u.k;
    out.found[u.idx] = 1;
    curD[u.idx] = u.d;
    curK[u.idx] = u.k;
    nextChanged[u.idx] = 1;
  }
}

void precomputeCandProjections(Vec3d d, std::span<const EndmemberCand> cands,
                               std::vector<double>& dots, std::vector<double>& rhss) {
  dots.resize(cands.size());
  rhss.resize(cands.size());
  for (std::size_t i = 0; i < cands.size(); ++i) {
    const Vec3d& v = cands[i].vec;
    dots[i] = (v.x * v.x) + (v.y * v.y) + (v.z * v.z);
    rhss[i] = (v.x * d.x) + (v.y * d.y) + (v.z * d.z);
  }
}

void considerEndmemberPair(const EndmemberCand& ci, const EndmemberCand& cj, double g11, double g22,
                           double b1, double b2, const PairSolveParams& params,
                           std::optional<TwoEndmemberSolution>& best,
                           std::pair<int, double>& bestKey) noexcept {
  if (g22 <= 1e-6) {
    return;
  }
  const auto ev = evaluateEndmemberPair(ci, cj, g11, g22, b1, b2, params);
  if (ev.has_value() && (!best.has_value() || ev->key < bestKey)) {
    bestKey = ev->key;
    best = ev->sol;
  }
}

}  // namespace

std::vector<std::int16_t> separableBoxCount(std::span<const std::uint8_t> mask, std::int32_t w,
                                            std::int32_t h, std::int32_t radius) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::int16_t> tmp(n, 0);
  horizontalBoxSum(mask, w, h, radius, tmp);
  std::vector<std::int16_t> out(n, 0);
  verticalBoxSum(tmp, w, h, radius, out);
  return out;
}

std::optional<TwoEndmemberSolution> twoEndmembersSolve(Vec3d d,
                                                       std::span<const EndmemberCand> cands,
                                                       bool allowZeroShare) {
  const std::size_t nc = cands.size();
  if (nc < 2) {
    return std::nullopt;
  }
  const PairSolveParams params{
      .d2 = (d.x * d.x) + (d.y * d.y) + (d.z * d.z),
      .minShare = allowZeroShare ? -0.005 : 0.02,
      .maxSum = allowZeroShare ? 1.03 : (kShareBound * 2.0),
      .allowZeroShare = allowZeroShare,
  };
  std::vector<double> dots;
  std::vector<double> rhss;
  precomputeCandProjections(d, cands, dots, rhss);

  std::optional<TwoEndmemberSolution> best;
  std::pair<int, double> bestKey{1, 1e18};
  for (std::size_t i = 0; i < nc; ++i) {
    if (dots[i] <= 1e-6) {
      continue;
    }
    for (std::size_t j = i + 1; j < nc; ++j) {
      considerEndmemberPair(cands[i], cands[j], dots[i], dots[j], rhss[i], rhss[j], params, best,
                            bestKey);
    }
  }
  return best;
}

RayPropResult rayProp3x3(std::span<const Vec3i16> diffI, std::span<const std::int32_t> dist2I,
                         std::span<const std::uint8_t> workActive, std::int32_t width,
                         std::int32_t height, std::int32_t passes,
                         std::span<const std::uint8_t> excludeMask) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  RayPropResult out;
  out.bestD.assign(dist2I.begin(), dist2I.end());
  out.bestK.assign(diffI.begin(), diffI.end());
  out.bestAlong.assign(dist2I.begin(), dist2I.end());
  out.found.assign(n, 0);

  const std::vector<std::uint32_t> allActive = collectActiveCoords(workActive, width, height);
  if (allActive.empty()) {
    return out;
  }

  std::vector<std::int32_t> curD(dist2I.begin(), dist2I.end());
  std::vector<Vec3i16> curK(diffI.begin(), diffI.end());
  std::vector<std::uint8_t> changed(n, 1);
  if (!excludeMask.empty()) {
    for (std::size_t i = 0; i < n; ++i) {
      if (excludeMask[i] != 0) {
        curD[i] = 0;
        changed[i] = 0;
      }
    }
  }

  std::vector<RayUpdate> updates;
  std::vector<std::uint8_t> nextChanged(n, 0);
  for (std::int32_t pass = 0; pass < passes; ++pass) {
    const RayPassState st{.diffI = diffI,
                          .dist2I = dist2I,
                          .curD = curD,
                          .curK = curK,
                          .changed = changed,
                          .width = width,
                          .height = height,
                          .checkChanged = (pass > 0)};
    collectRayPassUpdates(st, allActive, out, updates);
    if (updates.empty()) {
      break;
    }
    applyRayUpdates(updates, out, curD, curK, nextChanged);
    changed.swap(nextChanged);
  }
  return out;
}

UnmixResult unmixOpaqueTile(const ImageView& img, Rgba8 seedPx, std::span<const Rgb8> candInks,
                            std::span<const std::uint8_t> activeMask, std::int32_t tolerance) {
  const OpaqueBase b = buildOpaqueBase(img, seedPx, activeMask);
  UnmixResult out;
  bool usedPathC = false;
  if (!candInks.empty()) {
    const std::vector<Vec3d> kVecs = inkVectorsFromSeed(seedPx, candInks);
    if (!kVecs.empty()) {
      out = unmixPathC(img, b, kVecs, activeMask, tolerance);
      usedPathC = true;
    }
  }
  if (!usedPathC) {
    out = unmixPathD(img, seedPx, b, activeMask, tolerance);
  }
  if (b.anyTransparent) {
    const bool hasBg = !out.bgO.empty();
    const bool hasInfo = out.info.has_value();
    for (std::int32_t y = 0; y < b.h; ++y) {
      const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(b.w);
      const Rgba8* srcRow = img.data + static_cast<std::size_t>(y) * static_cast<std::size_t>(img.stride);
      for (std::int32_t x = 0; x < b.w; ++x) {
        if (srcRow[x].a == 0) {
          const std::size_t i = rowOff + static_cast<std::size_t>(x);
          out.wF[i] = 0.0;
          out.aInkF[i] = 0.0;
          out.h8[i] = 255;
          if (hasBg) out.bgO[i] = 0;
          if (hasInfo) {
            out.info->aF[i] = 1.0;
            out.info->one[i] = 0;
          }
        }
      }
    }
  }
  return out;
}

}  // namespace sf::fill::smart
