#include "smart_unmix.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

bool isNearAnyPackedRgb(Rgb8 prgb, std::span<const std::uint32_t> packed) noexcept {
  for (const std::uint32_t code : packed) {
    if (dist2Rgb(prgb, unpackRgb(code)) <= kLineSlack2) {
      return true;
    }
  }
  return false;
}

std::vector<std::uint32_t> collectOpaqueFlatRgb(const ImageView& img,
                                                std::span<const std::uint8_t> opaqueFlat) {
  std::vector<std::uint32_t> ofPacked;
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      if (opaqueFlat[idx2d(x, y, img.width)] != 0) {
        const Rgba8 p = img.at(x, y);
        ofPacked.push_back(packRgb(Rgb8{.r = p.r, .g = p.g, .b = p.b}));
      }
    }
  }
  dedupSortedU32(ofPacked);
  return ofPacked;
}

bool anyPixelDiffersFromOpaqueFlat(const ImageView& img, std::span<const std::uint8_t> opaqueFlat,
                                   std::span<const std::uint8_t> unsat) {
  const std::vector<std::uint32_t> ofPacked = collectOpaqueFlatRgb(img, opaqueFlat);
  if (ofPacked.empty()) {
    return false;
  }
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      if (unsat[idx2d(x, y, img.width)] == 0) {
        continue;
      }
      const Rgba8 p = img.at(x, y);
      if (!isNearAnyPackedRgb(Rgb8{.r = p.r, .g = p.g, .b = p.b}, ofPacked)) {
        return true;
      }
    }
  }
  return false;
}

void collectLocalMixColors(const ImageView& img, std::int32_t x, std::int32_t y,
                           std::span<const std::uint8_t> opaqueFlat, bool wantLocalInks,
                           std::vector<std::uint32_t>& bCols,
                           std::vector<std::uint32_t>& localInks) {
  const std::int32_t y0 = std::max(y - kInkWindow, 0);
  const std::int32_t y1 = std::min(y + kInkWindow + 1, img.height);
  const std::int32_t x0 = std::max(x - kInkWindow, 0);
  const std::int32_t x1 = std::min(x + kInkWindow + 1, img.width);
  for (std::int32_t ny = y0; ny < y1; ++ny) {
    for (std::int32_t nx = x0; nx < x1; ++nx) {
      const Rgba8 q = img.at(nx, ny);
      if (opaqueFlat[idx2d(nx, ny, img.width)] != 0) {
        bCols.push_back(packRgb(Rgb8{.r = q.r, .g = q.g, .b = q.b}));
      }
      if (wantLocalInks && q.a >= 24 && q.a < 255) {
        localInks.push_back(packRgb(Rgb8{.r = q.r, .g = q.g, .b = q.b}));
      }
    }
  }
  dedupSortedU32(bCols);
}

void evalMixForBase(Rgba8 p, Rgb8 b, std::span<const Rgb8> inks, bool hasKnownInks, bool& matched,
                    double& bestScore, double& bestT) noexcept {
  const double dpr = static_cast<double>(p.r) - static_cast<double>(b.r);
  const double dpg = static_cast<double>(p.g) - static_cast<double>(b.g);
  const double dpb = static_cast<double>(p.b) - static_cast<double>(b.b);
  const double dp2 = (dpr * dpr) + (dpg * dpg) + (dpb * dpb);
  for (const Rgb8 k : inks) {
    const double dkr = static_cast<double>(k.r) - static_cast<double>(b.r);
    const double dkg = static_cast<double>(k.g) - static_cast<double>(b.g);
    const double dkb = static_cast<double>(k.b) - static_cast<double>(b.b);
    const double dk2 = (dkr * dkr) + (dkg * dkg) + (dkb * dkb);
    const double along = (dpr * dkr) + (dpg * dkg) + (dpb * dkb);
    if (dk2 < kStrong2 || along < 0.0) {
      continue;
    }
    const double t = along / dk2;
    const double res2 = dp2 - (along * t);
    if (t >= 0.99 || res2 > kLineSlack2) {
      continue;
    }
    const double score = hasKnownInks ? res2 : -dk2;
    if (!matched || score < bestScore) {
      bestScore = score;
      bestT = clampDouble(t, 0.0, 1.0);
      matched = true;
    }
  }
}

std::optional<double> matchTransparentFillMix(const ImageView& img, std::int32_t x, std::int32_t y,
                                              std::span<const std::uint8_t> opaqueFlat,
                                              std::span<const Rgb8> kList) {
  std::vector<std::uint32_t> bCols;
  std::vector<std::uint32_t> localInks;
  collectLocalMixColors(img, x, y, opaqueFlat, kList.empty(), bCols, localInks);
  const Rgba8 p = img.at(x, y);
  if (bCols.empty() || isNearAnyPackedRgb(Rgb8{.r = p.r, .g = p.g, .b = p.b}, bCols)) {
    return std::nullopt;
  }
  std::vector<Rgb8> inks;
  if (!kList.empty()) {
    inks.assign(kList.begin(), kList.end());
  } else {
    dedupSortedU32(localInks);
    for (const std::uint32_t code : localInks) {
      inks.push_back(unpackRgb(code));
    }
  }
  if (inks.empty()) {
    return std::nullopt;
  }
  double bestT = 1.0;
  double bestScore = 1e18;
  bool matched = false;
  for (const std::uint32_t bCode : bCols) {
    evalMixForBase(p, unpackRgb(bCode), inks, !kList.empty(), matched, bestScore, bestT);
  }
  return matched ? std::optional<double>(bestT) : std::nullopt;
}

void refineSameTransparentMix(const ImageView& img, std::span<const std::uint8_t> unsat,
                              std::span<const Rgb8> knownInks, UnmixResult& out) {
  const std::vector<std::uint8_t> opaqueFlat = computeFlatMask(img, 255);
  if (!anyPixelDiffersFromOpaqueFlat(img, opaqueFlat, unsat)) {
    return;
  }
  const std::vector<std::uint8_t> nearFlat =
      dilateBool(opaqueFlat, img.width, img.height, kInkWindow);
  const std::vector<Rgb8> kList = dedupKnownInks(knownInks);
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      const std::size_t i = idx2d(x, y, img.width);
      if (unsat[i] == 0 || nearFlat[i] == 0) {
        continue;
      }
      if (const auto bestT = matchTransparentFillMix(img, x, y, opaqueFlat, kList)) {
        out.aInkF[i] = (static_cast<double>(img.at(x, y).a) * (1.0 / 255.0)) * (*bestT);
      }
    }
  }
}

UnmixResult unmixPathA(const ImageView& img, SmartFillMode mode, std::span<const Rgb8> knownInks,
                       std::span<const std::uint8_t> activeMask) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  UnmixResult out;
  out.width = w;
  out.height = h;
  out.wF.resize(n);
  out.aInkF.resize(n);
  out.h8.resize(n);
  std::vector<std::uint8_t> unsat(n, 0);
  bool anyUnsat = false;
  for (std::int32_t y = 0; y < h; ++y) {
    for (std::int32_t x = 0; x < w; ++x) {
      const std::size_t i = idx2d(x, y, w);
      const std::uint8_t a = img.at(x, y).a;
      const double af = static_cast<double>(a) * (1.0 / 255.0);
      out.wF[i] = 1.0 - af;
      out.aInkF[i] = af;
      out.h8[i] = a;
      if (a > 0 && a < 255 && (activeMask.empty() || activeMask[i] != 0)) {
        unsat[i] = 1;
        anyUnsat = true;
      }
    }
  }
  if (mode == SmartFillMode::SameTransparent && anyUnsat) {
    refineSameTransparentMix(img, unsat, knownInks, out);
  }
  return out;
}

std::optional<double> matchKnownInkRefill(Vec3d d, double d2,
                                          std::span<const Vec3d> kVecs) noexcept {
  double bestOff2 = kLineSlack2 + 1.0;
  std::optional<double> tBest;
  for (const Vec3d& kv : kVecs) {
    const double dk = (kv.x * kv.x) + (kv.y * kv.y) + (kv.z * kv.z);
    const double along = (d.x * kv.x) + (d.y * kv.y) + (d.z * kv.z);
    if (along <= 0.0) {
      continue;
    }
    const double t = along / dk;
    if (t > 1.0 + (2.0 / fsqrt(dk))) {
      continue;
    }
    const double off2 = d2 - (along * t);
    if (off2 <= kLineSlack2 && off2 < bestOff2) {
      bestOff2 = off2;
      tBest = clampDouble(t, 0.0, 1.0);
    }
  }
  return tBest;
}

bool betterVec3Tie(Vec3d cand, Vec3d best) noexcept {
  if (cand.x != best.x) {
    return cand.x < best.x;
  }
  if (cand.y != best.y) {
    return cand.y < best.y;
  }
  return cand.z < best.z;
}

void considerLocalRefillNeighbor(Vec3d d, double d2, Vec3d cd, double candD, double& bestD,
                                 double& bestAlong, Vec3d& bestDiff) noexcept {
  if (candD <= d2 || candD < bestD) {
    return;
  }
  if (candD == bestD && !betterVec3Tie(cd, bestDiff)) {
    return;
  }
  const double along = (cd.x * d.x) + (cd.y * d.y) + (cd.z * d.z);
  if (along > 0.0 && ((d2 * candD) - (along * along)) <= (kLineSlack2 * candD)) {
    bestD = candD;
    bestAlong = along;
    bestDiff = cd;
  }
}

double matchLocalWindowRefill(const ImageView& img, std::int32_t x, std::int32_t y, Vec3d d,
                              double d2, std::span<const Vec3d> diff,
                              std::span<const double> dist2) noexcept {
  constexpr std::int32_t kRadius = 5;
  const std::int32_t y0 = std::max(y - kRadius, 0);
  const std::int32_t y1 = std::min(y + kRadius + 1, img.height);
  const std::int32_t x0 = std::max(x - kRadius, 0);
  const std::int32_t x1 = std::min(x + kRadius + 1, img.width);
  double bestD = d2;
  double bestAlong = d2;
  Vec3d bestDiff = d;
  for (std::int32_t ny = y0; ny < y1; ++ny) {
    for (std::int32_t nx = x0; nx < x1; ++nx) {
      if (img.at(nx, ny).a >= 20) {
        const std::size_t ni = idx2d(nx, ny, img.width);
        considerLocalRefillNeighbor(d, d2, diff[ni], dist2[ni], bestD, bestAlong, bestDiff);
      }
    }
  }
  return clampDouble(bestAlong / std::max(bestD, 1e-12), 0.0, 1.0);
}

void computeSeedDiffs(const ImageView& img, Rgba8 seedPx, std::vector<Vec3d>& diff,
                      std::vector<double>& dist2) {
  const double sr = static_cast<double>(seedPx.r);
  const double sg = static_cast<double>(seedPx.g);
  const double sb = static_cast<double>(seedPx.b);
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      const Rgba8 p = img.at(x, y);
      if (p.a == 0) {
        continue;  // Never read RGB of clear pixels.
      }
      const std::size_t i = idx2d(x, y, img.width);
      const double dx = sr - static_cast<double>(p.r);
      const double dy = sg - static_cast<double>(p.g);
      const double dz = sb - static_cast<double>(p.b);
      diff[i] = Vec3d{.x = dx, .y = dy, .z = dz};
      dist2[i] = (dx * dx) + (dy * dy) + (dz * dz);
    }
  }
}

void unmixPathBPixel(const ImageView& img, std::int32_t x, std::int32_t y, Rgba8 seedPx,
                     double aSNorm, std::span<const Vec3d> kVecs, std::span<const Vec3d> diff,
                     std::span<const double> dist2, std::span<const std::uint8_t> activeMask,
                     UnmixResult& out) noexcept {
  const std::size_t i = idx2d(x, y, img.width);
  const Rgba8 p = img.at(x, y);
  if (p == seedPx) {
    out.wF[i] = 1.0;
    return;
  }
  if (p.a == 0 || (!activeMask.empty() && activeMask[i] == 0)) {
    return;
  }
  const double af = static_cast<double>(p.a) * (1.0 / 255.0);
  if (dist2[i] <= 0.0) {
    out.wF[i] = af;
    return;
  }
  const auto kMatch = matchKnownInkRefill(diff[i], dist2[i], kVecs);
  const double tBest = kMatch.has_value()
                           ? *kMatch
                           : matchLocalWindowRefill(img, x, y, diff[i], dist2[i], diff, dist2);
  out.aInkF[i] = af * tBest;
  out.wF[i] = std::min((af * (1.0 - tBest)) / aSNorm, 1.0 - out.aInkF[i]);
}

UnmixResult unmixPathB(const ImageView& img, Rgba8 seedPx, std::span<const Rgb8> candInks,
                       std::span<const std::uint8_t> activeMask) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  UnmixResult out;
  out.width = w;
  out.height = h;
  out.wF.assign(n, 0.0);
  out.aInkF.assign(n, 0.0);
  out.h8.assign(n, 0);

  std::vector<Vec3d> diff(n);
  std::vector<double> dist2(n, 0.0);
  computeSeedDiffs(img, seedPx, diff, dist2);
  const std::vector<Vec3d> kVecs = inkVectorsFromSeed(seedPx, candInks);
  const double aSNorm = std::max(static_cast<double>(seedPx.a) * (1.0 / 255.0), 1e-9);
  for (std::int32_t y = 0; y < h; ++y) {
    for (std::int32_t x = 0; x < w; ++x) {
      unmixPathBPixel(img, x, y, seedPx, aSNorm, kVecs, diff, dist2, activeMask, out);
    }
  }
  for (std::size_t i = 0; i < n; ++i) {
    out.h8[i] = clampByte(roundEven((1.0 - out.wF[i]) * 255.0));
  }
  return out;
}

}  // namespace

UnmixResult unmixTile(const ImageView& img, Rgba8 seedPx, SmartFillMode mode,
                      std::span<const Rgb8> knownInks, std::span<const std::uint8_t> activeMask,
                      bool inksPrevalidated, std::span<const std::uint8_t> rimMask,
                      std::int32_t tolerance) {
  if ((mode == SmartFillMode::Below && seedPx.a < 255) || seedPx.a == 0) {
    return unmixPathA(img, mode, knownInks, activeMask);
  }
  std::vector<Rgb8> candInks = dedupKnownInks(knownInks);
  if (!candInks.empty() && !inksPrevalidated) {
    const RimVotes votes = rimVoteKnownInksTile(img, seedPx, mode, candInks, rimMask);
    candInks = filterValidatedInks(candInks, votes);
  }
  if (mode == SmartFillMode::SameTransparent) {
    return unmixPathB(img, seedPx, candInks, activeMask);
  }
  return unmixOpaqueTile(img, seedPx, candInks, activeMask, tolerance);
}

}  // namespace sf::fill::smart
