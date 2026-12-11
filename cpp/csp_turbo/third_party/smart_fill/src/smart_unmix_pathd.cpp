#include <algorithm>
#include <cstddef>
#include <cstdint>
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

struct RayBucket {
  std::int64_t kx;
  std::int64_t ky;
  std::int64_t kz;
  Vec3d vec;
  double vn2;
};

std::vector<std::tuple<double, double, double>> collectUniqueRayVecs(
    const OpaqueBase& b, std::span<const std::uint8_t> valid2Src, std::span<const Vec3d> inkBest,
    std::int32_t x, std::int32_t y) {
  const std::int32_t y0 = std::max(y - kInkWindow, 0);
  const std::int32_t y1 = std::min(y + kInkWindow + 1, b.h);
  const std::int32_t x0 = std::max(x - kInkWindow, 0);
  const std::int32_t x1 = std::min(x + kInkWindow + 1, b.w);
  std::vector<std::tuple<double, double, double>> uniq;
  for (std::int32_t ny = y0; ny < y1; ++ny) {
    for (std::int32_t nx = x0; nx < x1; ++nx) {
      const std::size_t ni = idx2d(nx, ny, b.w);
      if (valid2Src[ni] != 0) {
        const Vec3d& v = inkBest[ni];
        uniq.emplace_back(v.x, v.y, v.z);
      }
    }
  }
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
  return uniq;
}

bool insertRayBucket(double vx, double vy, double vz, std::vector<RayBucket>& strongest) {
  const double vn2 = (vx * vx) + (vy * vy) + (vz * vz);
  const double vn = fsqrt(vn2);
  if (vn <= 1e-9) {
    return true;
  }
  const double invN = 32.0 / vn;
  const std::int64_t kx = roundEven(vx * invN);
  const std::int64_t ky = roundEven(vy * invN);
  const std::int64_t kz = roundEven(vz * invN);
  auto it = std::find_if(strongest.begin(), strongest.end(), [&](const RayBucket& rb) {
    return rb.kx == kx && rb.ky == ky && rb.kz == kz;
  });
  if (it == strongest.end()) {
    if (static_cast<std::int32_t>(strongest.size()) >= kMaxLocalRays) {
      return false;
    }
    strongest.push_back(RayBucket{kx, ky, kz, Vec3d{.x = vx, .y = vy, .z = vz}, vn2});
  } else if (vn2 > it->vn2) {
    it->vec = Vec3d{.x = vx, .y = vy, .z = vz};
    it->vn2 = vn2;
  }
  return true;
}

bool collectLocalRayCands(const OpaqueBase& b, std::span<const std::uint8_t> valid2Src,
                          std::span<const Vec3d> inkBest, std::int32_t x, std::int32_t y,
                          std::vector<EndmemberCand>& cands) {
  cands.clear();
  const auto uniq = collectUniqueRayVecs(b, valid2Src, inkBest, x, y);
  std::vector<RayBucket> strongest;
  strongest.reserve(static_cast<std::size_t>(kMaxLocalRays));
  for (const auto& [vx, vy, vz] : uniq) {
    if (!insertRayBucket(vx, vy, vz, strongest)) {
      return false;
    }
  }
  if (strongest.size() < 2) {
    return false;
  }
  for (const RayBucket& rb : strongest) {
    cands.push_back(EndmemberCand{.vec = rb.vec, .isInk = true});
  }
  return true;
}

std::int32_t findMatchingMixEntry(const OpaqueBase& b, std::span<const std::int32_t> mixIdx,
                                  std::int32_t x, std::int32_t y, std::int64_t k0, std::int64_t k1,
                                  std::int64_t k2) noexcept {
  const std::int32_t y0 = std::max(y - kInkWindow, 0);
  const std::int32_t y1 = std::min(y + kInkWindow + 1, b.h);
  const std::int32_t x0 = std::max(x - kInkWindow, 0);
  const std::int32_t x1 = std::min(x + kInkWindow + 1, b.w);
  for (std::int32_t ny = y0; ny < y1; ++ny) {
    for (std::int32_t nx = x0; nx < x1; ++nx) {
      const std::size_t ni = idx2d(nx, ny, b.w);
      const std::int32_t mi = mixIdx[ni];
      if (mi >= 0 && b.diffI[ni].x == k0 && b.diffI[ni].y == k1 && b.diffI[ni].z == k2) {
        return mi;
      }
    }
  }
  return -1;
}

void tryInheritMixPair(const OpaqueBase& b, std::span<const std::int32_t> mixIdx,
                       std::span<const MixPairEntry> mixPairs, std::int32_t x, std::int32_t y,
                       std::size_t i, std::vector<EndmemberCand>& pairCands, PixelOnlyInfo& info) {
  const std::int32_t foundMix =
      findMatchingMixEntry(b, mixIdx, x, y, roundEven(info.inkBest[i].x),
                           roundEven(info.inkBest[i].y), roundEven(info.inkBest[i].z));
  if (foundMix < 0) {
    return;
  }
  const MixPairEntry& m = mixPairs[static_cast<std::size_t>(foundMix)];
  pairCands[0] = EndmemberCand{.vec = m.ink1, .isInk = true};
  pairCands[1] = EndmemberCand{.vec = m.ink2, .isInk = true};
  const Vec3d dVec{.x = static_cast<double>(b.diffI[i].x),
                   .y = static_cast<double>(b.diffI[i].y),
                   .z = static_cast<double>(b.diffI[i].z)};
  if (const auto got = twoEndmembersSolve(dVec, pairCands, false)) {
    info.aF[i] = clampDouble(got->a1 + got->a2, 0.0, 1.0);
    info.one[i] = 0;
    info.pairs.push_back(MixPairEntry{.y = y,
                                      .x = x,
                                      .ink1 = got->c1.vec,
                                      .ink2 = got->c2.vec,
                                      .share1 = got->a1,
                                      .share2 = got->a2});
  }
}

void inheritLocalMixPairs(const OpaqueBase& b, std::span<const std::uint8_t> foundFull,
                          std::span<const std::int32_t> mixIdx,
                          std::span<const MixPairEntry> mixPairs, PixelOnlyInfo& info) {
  std::vector<EndmemberCand> pairCands(2);
  for (std::int32_t y = 0; y < b.h; ++y) {
    for (std::int32_t x = 0; x < b.w; ++x) {
      const std::size_t i = idx2d(x, y, b.w);
      if (b.active[i] != 0 && foundFull[i] != 0 && b.wideFlat[i] == 0) {
        tryInheritMixPair(b, mixIdx, mixPairs, x, y, i, pairCands, info);
      }
    }
  }
}

struct PathDMasks {
  std::vector<std::uint8_t> allNz;
  std::vector<std::uint8_t> workActive;
  bool anyWork = false;
};

PathDMasks initPathDMasks(const OpaqueBase& b, std::span<const std::uint8_t> activeMask) {
  PathDMasks m;
  m.allNz.assign(b.n, 0);
  m.workActive.assign(b.n, 0);
  const std::vector<std::uint8_t> workDil = activeMask.empty()
                                                ? std::vector<std::uint8_t>{}
                                                : dilateBool(activeMask, b.w, b.h, kInkWindow);
  for (std::size_t i = 0; i < b.n; ++i) {
    if (b.dist2I[i] > 0) {
      m.allNz[i] = 1;
      if (workDil.empty() || workDil[i] != 0) {
        m.workActive[i] = 1;
        m.anyWork = true;
      }
    }
  }
  return m;
}

bool populatePathDRayInfo(const OpaqueBase& b, std::span<const std::uint8_t> allNz,
                          const RayPropResult& rp, PixelOnlyInfo& info,
                          std::vector<std::uint8_t>& foundFull,
                          std::vector<std::uint8_t>& bgOD) noexcept {
  bool anyBgO = false;
  for (std::size_t i = 0; i < b.n; ++i) {
    if (allNz[i] != 0) {
      info.aF[i] = clampDouble(
          static_cast<double>(rp.bestAlong[i]) / std::max(static_cast<double>(rp.bestD[i]), 1.0),
          0.0, 1.0);
    }
    info.bestD[i] = static_cast<double>(rp.bestD[i]);
    info.inkBest[i] = Vec3d{.x = static_cast<double>(rp.bestK[i].x),
                            .y = static_cast<double>(rp.bestK[i].y),
                            .z = static_cast<double>(rp.bestK[i].z)};
    if (b.wideFlat[i] == 0) {
      continue;
    }
    if (foundFull[i] != 0 && info.aF[i] < 0.95) {
      bgOD[i] = 1;
      anyBgO = true;
    }
    info.aF[i] = 1.0;
    foundFull[i] = 0;
    info.bestD[i] = static_cast<double>(b.dist2I[i]);
    info.inkBest[i] = Vec3d{.x = static_cast<double>(b.diffI[i].x),
                            .y = static_cast<double>(b.diffI[i].y),
                            .z = static_cast<double>(b.diffI[i].z)};
  }
  return anyBgO;
}

void solvePathDTwoInkMixes(const OpaqueBase& b, std::span<const std::uint8_t> workActive,
                           std::span<const std::uint8_t> foundFull,
                           std::span<const std::uint8_t> flat,
                           std::span<const std::uint8_t> valid2Src, PixelOnlyInfo& info,
                           std::vector<std::int32_t>& mixIdx,
                           std::vector<MixPairEntry>& mixAtList) {
  const std::vector<std::int16_t> cnt2 = separableBoxCount(valid2Src, b.w, b.h, kInkWindow);
  std::vector<EndmemberCand> cands;
  for (std::int32_t y = 0; y < b.h; ++y) {
    for (std::int32_t x = 0; x < b.w; ++x) {
      const std::size_t i = idx2d(x, y, b.w);
      if (workActive[i] == 0 || foundFull[i] != 0 || flat[i] != 0 || b.wideFlat[i] != 0 ||
          cnt2[i] < 2) {
        continue;
      }
      if (!collectLocalRayCands(b, valid2Src, info.inkBest, x, y, cands)) {
        continue;
      }
      const Vec3d dVec{.x = static_cast<double>(b.diffI[i].x),
                       .y = static_cast<double>(b.diffI[i].y),
                       .z = static_cast<double>(b.diffI[i].z)};
      if (const auto got = twoEndmembersSolve(dVec, cands, false)) {
        info.aF[i] = clampDouble(got->a1 + got->a2, 0.0, 1.0);
        info.one[i] = 0;
        const MixPairEntry entry{.y = y,
                                 .x = x,
                                 .ink1 = got->c1.vec,
                                 .ink2 = got->c2.vec,
                                 .share1 = got->a1,
                                 .share2 = got->a2};
        info.pairs.push_back(entry);
        mixIdx[i] = static_cast<std::int32_t>(mixAtList.size());
        mixAtList.push_back(entry);
      }
    }
  }
}

void finalizePathDOutput(const OpaqueBase& b, std::span<const std::uint8_t> foundFull,
                         std::int32_t tolerance, PixelOnlyInfo& info, UnmixResult& out) noexcept {
  const std::int32_t reach = tolerance > 0 ? toleranceReach(tolerance) : -1;
  for (std::size_t i = 0; i < b.n; ++i) {
    const bool inTol = reach >= 0 && foundFull[i] == 0 && b.wideFlat[i] == 0 && info.one[i] != 0 &&
                       b.dist2I[i] > 0 && withinReach(b.diffI[i], reach);
    if (inTol) {
      info.aF[i] = 0.0;
    }
    const bool isWf = b.wideFlat[i] != 0;
    out.wF[i] = isWf ? 0.0 : (1.0 - info.aF[i]);
    out.aInkF[i] = isWf ? 0.0 : info.aF[i];
    out.h8[i] = clampByte(roundEven((1.0 - out.wF[i]) * 255.0));
    info.one[i] = (info.one[i] != 0 && b.dist2I[i] > 0 && !isWf) ? 1 : 0;
  }
}

}  // namespace

UnmixResult unmixPathD(const ImageView& img, Rgba8 seedPx, const OpaqueBase& b,
                       std::span<const std::uint8_t> activeMask, std::int32_t tolerance) {
  UnmixResult out;
  out.width = b.w;
  out.height = b.h;
  out.wF.assign(b.n, 1.0);
  out.aInkF.assign(b.n, 0.0);
  out.h8.assign(b.n, 0);
  if (!b.anyNonZero) {
    return out;
  }
  const PathDMasks masks = initPathDMasks(b, activeMask);
  if (!masks.anyWork) {
    return out;
  }

  const RayPropResult rp = rayProp3x3(b.diffI, b.dist2I, masks.allNz, b.w, b.h, kInkWindow);
  PixelOnlyInfo info;
  info.width = b.w;
  info.height = b.h;
  info.aF.assign(b.n, 0.0);
  info.bestD.assign(b.n, 0.0);
  info.inkBest.resize(b.n);
  info.one.assign(b.n, 1);
  info.seedRgb = Vec3d{.x = static_cast<double>(seedPx.r),
                       .y = static_cast<double>(seedPx.g),
                       .z = static_cast<double>(seedPx.b)};

  std::vector<std::uint8_t> foundFull = rp.found;
  std::vector<std::uint8_t> bgOD(b.n, 0);
  const bool anyBgO = populatePathDRayInfo(b, masks.allNz, rp, info, foundFull, bgOD);

  const std::vector<std::uint8_t> flat = computeFlatMask(img, 255);
  std::vector<std::uint8_t> valid2Src(b.n, 0);
  bool anyValid2 = false;
  for (std::size_t i = 0; i < b.n; ++i) {
    if ((foundFull[i] != 0 || flat[i] != 0) && b.dist2I[i] >= static_cast<std::int32_t>(kStrong2)) {
      valid2Src[i] = 1;
      anyValid2 = true;
    }
  }
  std::vector<std::int32_t> mixIdx(b.n, -1);
  std::vector<MixPairEntry> mixAtList;
  if (anyValid2) {
    solvePathDTwoInkMixes(b, masks.workActive, foundFull, flat, valid2Src, info, mixIdx, mixAtList);
  }
  if (!mixAtList.empty()) {
    inheritLocalMixPairs(b, foundFull, mixIdx, mixAtList, info);
  }

  finalizePathDOutput(b, foundFull, tolerance, info, out);
  if (anyBgO) {
    out.bgO = std::move(bgOD);
  }
  out.info = std::move(info);
  return out;
}

}  // namespace sf::fill::smart
