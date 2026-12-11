#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "smart_unmix.hpp"

namespace sf::fill::smart {

void dedupSortedU32(std::vector<std::uint32_t>& vals) {
  std::sort(vals.begin(), vals.end());
  vals.erase(std::unique(vals.begin(), vals.end()), vals.end());
}

namespace {

constexpr bool sameRgb(Rgba8 a, Rgba8 b) noexcept {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

constexpr double lumaOf(Rgb8 c) noexcept {
  return (0.299 * static_cast<double>(c.r)) + (0.587 * static_cast<double>(c.g)) +
         (0.114 * static_cast<double>(c.b));
}

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

std::vector<std::uint8_t> horizontalFlatRuns(const ImageView& img, std::int32_t coreR) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  const std::int32_t need = (2 * coreR) + 1;
  std::vector<std::uint8_t> hOk(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  for (std::int32_t y = 0; y < h; ++y) {
    std::int32_t run = 0;
    for (std::int32_t x = 0; x < w; ++x) {
      const Rgba8 cur = img.at(x, y);
      if (cur.a != 255) {
        run = 0;
        continue;
      }
      if (x > 0 && img.at(x - 1, y).a == 255 && sameRgb(cur, img.at(x - 1, y))) {
        ++run;
      } else {
        run = 1;
      }
      if (run >= need) {
        hOk[idx2d(x - coreR, y, w)] = 1;
      }
    }
  }
  return hOk;
}

std::vector<std::uint8_t> verticalFlatCores(const ImageView& img, std::span<const std::uint8_t> hOk,
                                            std::int32_t coreR,
                                            std::vector<std::uint32_t>& coreColors) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  const std::int32_t need = (2 * coreR) + 1;
  std::vector<std::uint8_t> core(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  for (std::int32_t x = coreR; x < w - coreR; ++x) {
    std::int32_t run = 0;
    for (std::int32_t y = 0; y < h; ++y) {
      if (hOk[idx2d(x, y, w)] == 0) {
        run = 0;
        continue;
      }
      if (y > 0 && hOk[idx2d(x, y - 1, w)] != 0 && sameRgb(img.at(x, y), img.at(x, y - 1))) {
        ++run;
      } else {
        run = 1;
      }
      if (run >= need) {
        const std::int32_t cy = y - coreR;
        core[idx2d(x, cy, w)] = 1;
        const Rgba8 px = img.at(x, cy);
        coreColors.push_back(packRgb(Rgb8{.r = px.r, .g = px.g, .b = px.b}));
      }
    }
  }
  dedupSortedU32(coreColors);
  return core;
}

bool hasMatchingCardinalNeighbor(const ImageView& img, std::int32_t sx, std::int32_t sy,
                                 Rgba8 rawSeed) noexcept {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDirs = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
  for (const auto& [dy, dx] : kDirs) {
    const std::int32_t ny = sy + dy;
    const std::int32_t nx = sx + dx;
    if (ny >= 0 && ny < img.height && nx >= 0 && nx < img.width && img.at(nx, ny) == rawSeed) {
      return true;
    }
  }
  return false;
}

Rgba8 resolveTransparentSeed(const ImageView& img, std::int32_t sx, std::int32_t sy,
                             Rgba8 rawSeed) noexcept {
  const std::int32_t sa = rawSeed.a;
  if (sa <= 0 || sa >= 255) {
    return rawSeed;
  }
  const std::int32_t y0 = std::max(sy - 4, 0);
  const std::int32_t y1 = std::min(sy + 5, img.height);
  const std::int32_t x0 = std::max(sx - 4, 0);
  const std::int32_t x1 = std::min(sx + 5, img.width);
  bool hasClear = false;
  bool hasStrongerSameRgb = false;
  const Rgb8 rawRgb{.r = rawSeed.r, .g = rawSeed.g, .b = rawSeed.b};
  for (std::int32_t y = y0; y < y1; ++y) {
    for (std::int32_t x = x0; x < x1; ++x) {
      const Rgba8 p = img.at(x, y);
      if (p.a == 0) {
        hasClear = true;
      } else if (static_cast<std::int32_t>(p.a) > sa + 16 &&
                 dist2Rgb(Rgb8{.r = p.r, .g = p.g, .b = p.b}, rawRgb) <= kLineSlack2) {
        hasStrongerSameRgb = true;
      }
    }
  }
  if (hasClear && hasStrongerSameRgb) {
    return Rgba8{0, 0, 0, 0};
  }
  return rawSeed;
}

std::vector<Rgb8> collectMaskedUniqueRgb(const ImageView& sub, std::span<const std::uint8_t> mask) {
  std::vector<std::uint32_t> packed;
  for (std::int32_t y = 0; y < sub.height; ++y) {
    for (std::int32_t x = 0; x < sub.width; ++x) {
      if (mask[idx2d(x, y, sub.width)] != 0) {
        const Rgba8 p = sub.at(x, y);
        packed.push_back(packRgb(Rgb8{.r = p.r, .g = p.g, .b = p.b}));
      }
    }
  }
  dedupSortedU32(packed);
  std::vector<Rgb8> out;
  out.reserve(packed.size());
  for (const std::uint32_t v : packed) {
    out.push_back(unpackRgb(v));
  }
  return out;
}

std::vector<Rgb8> collectSeedInkCandidates(const ImageView& sub, std::span<const Rgb8> knownInks,
                                           bool useWide,
                                           const std::vector<std::uint32_t>& wfPacked) {
  std::vector<Rgb8> out;
  if (!knownInks.empty()) {
    const std::size_t count = std::min(knownInks.size(), kMaxKnownInks);
    out.assign(knownInks.begin(), knownInks.begin() + static_cast<std::ptrdiff_t>(count));
    return out;
  }
  std::vector<std::uint32_t> packed;
  for (std::int32_t y = 0; y < sub.height; ++y) {
    for (std::int32_t x = 0; x < sub.width; ++x) {
      const Rgba8 p = sub.at(x, y);
      const std::uint32_t code = packRgb(Rgb8{.r = p.r, .g = p.g, .b = p.b});
      if (!useWide || !std::binary_search(wfPacked.begin(), wfPacked.end(), code)) {
        packed.push_back(code);
      }
    }
  }
  dedupSortedU32(packed);
  out.reserve(packed.size());
  for (const std::uint32_t v : packed) {
    out.push_back(unpackRgb(v));
  }
  return out;
}

bool hasStrongerRayNeighbor(const ImageView& sub, Rgb8 fc, double vx, double vy, double vz,
                            double dk, double ak) noexcept {
  const double minSAk = ak <= 0.85 ? std::min(ak + 0.08, 0.995) : std::max(ak + 0.005, 0.99);
  for (std::int32_t y = 0; y < sub.height; ++y) {
    for (std::int32_t x = 0; x < sub.width; ++x) {
      const Rgba8 p = sub.at(x, y);
      const double dr = static_cast<double>(fc.r) - static_cast<double>(p.r);
      const double dg = static_cast<double>(fc.g) - static_cast<double>(p.g);
      const double db = static_cast<double>(fc.b) - static_cast<double>(p.b);
      const double sAl = (dr * vx) + (dg * vy) + (db * vz);
      const double sAk = sAl / dk;
      const double sOff2 = ((dr * dr) + (dg * dg) + (db * db)) - (sAl * sAk);
      if (sAk >= minSAk && sAk <= 1.02 && sOff2 <= kLineSlack2) {
        return true;
      }
    }
  }
  return false;
}

bool seedLiesOnAnyInkRay(const ImageView& sub, Rgb8 rawRgb, Rgb8 fc, double d2,
                         std::span<const Rgb8> inkCands) noexcept {
  const double dr = static_cast<double>(fc.r) - static_cast<double>(rawRgb.r);
  const double dg = static_cast<double>(fc.g) - static_cast<double>(rawRgb.g);
  const double db = static_cast<double>(fc.b) - static_cast<double>(rawRgb.b);
  for (const Rgb8 k : inkCands) {
    const double vx = static_cast<double>(fc.r) - static_cast<double>(k.r);
    const double vy = static_cast<double>(fc.g) - static_cast<double>(k.g);
    const double vz = static_cast<double>(fc.b) - static_cast<double>(k.b);
    const double dk = (vx * vx) + (vy * vy) + (vz * vz);
    if (dk < kStrong2) {
      continue;
    }
    const double along = (dr * vx) + (dg * vy) + (db * vz);
    if (along <= 0.0) {
      continue;
    }
    const double ak = along / dk;
    if (ak > 0.99 || (d2 - (along * ak)) > kLineSlack2) {
      continue;
    }
    if (ak > 0.35 && !hasStrongerRayNeighbor(sub, fc, vx, vy, vz, dk, ak)) {
      continue;
    }
    return true;
  }
  return false;
}

std::optional<Rgba8> fallbackLighterPaper(const ImageView& img, std::int32_t sx, std::int32_t sy,
                                          Rgb8 rawRgb, double pLuma,
                                          std::span<const Rgb8> flatCols) noexcept {
  double minLuma = 1e9;
  const std::int32_t y0 = std::max(sy - 1, 0);
  const std::int32_t y1 = std::min(sy + 2, img.height);
  const std::int32_t x0 = std::max(sx - 1, 0);
  const std::int32_t x1 = std::min(sx + 2, img.width);
  for (std::int32_t y = y0; y < y1; ++y) {
    for (std::int32_t x = x0; x < x1; ++x) {
      const Rgba8 p = img.at(x, y);
      minLuma = std::min(minLuma, lumaOf(Rgb8{.r = p.r, .g = p.g, .b = p.b}));
    }
  }
  if (minLuma > pLuma - 24.0) {
    return std::nullopt;
  }
  bool hasBest = false;
  Rgb8 bestCol{};
  double bestD2 = 1e18;
  for (const Rgb8 fc : flatCols) {
    if (lumaOf(fc) <= pLuma) {
      continue;
    }
    const double d2 = dist2Rgb(fc, rawRgb);
    if (!hasBest || d2 < bestD2) {
      hasBest = true;
      bestCol = fc;
      bestD2 = d2;
    }
  }
  if (hasBest) {
    return Rgba8{.r = bestCol.r, .g = bestCol.g, .b = bestCol.b, .a = 255};
  }
  return std::nullopt;
}

std::optional<Rgba8> matchOpaqueSeedRay(const ImageView& sub, Rgb8 rawRgb, double pLuma,
                                        std::span<const Rgb8> flatCols,
                                        std::span<const Rgb8> inkCands) {
  std::optional<Rgba8> bestS;
  std::pair<int, double> bestKey{2, 1e18};
  for (const Rgb8 fc : flatCols) {
    const double d2 = dist2Rgb(fc, rawRgb);
    const std::pair<int, double> key{lumaOf(fc) < pLuma ? 1 : 0, d2};
    if (d2 <= 0.0 || (bestS.has_value() && key >= bestKey)) {
      continue;
    }
    if (seedLiesOnAnyInkRay(sub, rawRgb, fc, d2, inkCands)) {
      bestKey = key;
      bestS = Rgba8{.r = fc.r, .g = fc.g, .b = fc.b, .a = 255};
    }
  }
  return bestS;
}

Rgba8 resolveOpaqueSeed(const ImageView& img, std::int32_t sx, std::int32_t sy, Rgba8 rawSeed,
                        std::span<const Rgb8> knownInks) {
  const std::int32_t wy0 = std::max(sy - 16, 0);
  const std::int32_t wy1 = std::min(sy + 17, img.height);
  const std::int32_t wx0 = std::max(sx - 16, 0);
  const std::int32_t wx1 = std::min(sx + 17, img.width);
  const ImageView subWf = subView(img, wx0, wy0, wx1 - wx0, wy1 - wy0);
  const ImageView sub = subView(img, std::max(sx - 4, 0), std::max(sy - 4, 0),
                                std::min(sx + 5, img.width) - std::max(sx - 4, 0),
                                std::min(sy + 5, img.height) - std::max(sy - 4, 0));

  std::vector<Rgb8> flatCols = collectMaskedUniqueRgb(subWf, computeWideFlatMask(subWf));
  const bool useWide = !flatCols.empty();
  std::vector<std::uint32_t> wfPacked;
  if (useWide) {
    wfPacked.reserve(flatCols.size());
    for (const Rgb8 c : flatCols) {
      wfPacked.push_back(packRgb(c));
    }
  } else {
    flatCols = collectMaskedUniqueRgb(sub, computeFlatMask(sub, 255));
    if (flatCols.empty()) {
      return rawSeed;
    }
  }
  const Rgb8 rawRgb{.r = rawSeed.r, .g = rawSeed.g, .b = rawSeed.b};
  const double pLuma = lumaOf(rawRgb);
  const std::vector<Rgb8> inkCands = collectSeedInkCandidates(sub, knownInks, useWide, wfPacked);
  if (const auto bestS = matchOpaqueSeedRay(sub, rawRgb, pLuma, flatCols, inkCands)) {
    return *bestS;
  }
  if (useWide) {
    if (const auto paper = fallbackLighterPaper(img, sx, sy, rawRgb, pLuma, flatCols)) {
      return *paper;
    }
  }
  return rawSeed;
}

bool pixelMatchesSeed(Rgba8 p, Rgba8 seedPx, bool opaqueOnly) noexcept {
  if (opaqueOnly) {
    return p.a == 255 && p.r == seedPx.r && p.g == seedPx.g && p.b == seedPx.b;
  }
  return p == seedPx;
}

struct LazySeedBlock {
  std::int32_t x0 = 0;
  std::int32_t y0 = 0;
  std::int32_t bw = 0;
  std::int32_t bh = 0;
  std::vector<std::uint8_t> eq;
  std::vector<std::uint8_t> vis;
};

struct LazyFloodState {
  static constexpr std::int32_t kBlock = 64;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::int32_t gridW = 0;
  std::int32_t gridH = 0;
  Rgba8 seedPx;
  bool opaqueOnly = false;
  const PixelReader* readPixel = nullptr;
  const StopCheck* shouldStop = nullptr;
  bool hasStop = false;
  bool stopped = false;
  std::vector<std::unique_ptr<LazySeedBlock>> blockGrid;
  std::vector<LazySeedBlock*> activeBlocks;
  std::int32_t minY = 0;
  std::int32_t maxY = 0;
  std::int32_t minX = 0;
  std::int32_t maxX = 0;
};

bool lazyShouldStop(LazyFloodState& st) {
  if (st.stopped) {
    return true;
  }
  if (st.hasStop && (*st.shouldStop)()) {
    st.stopped = true;
    return true;
  }
  return false;
}

LazySeedBlock* getOrBuildBlock(LazyFloodState& st, std::int32_t by, std::int32_t bx) {
  const std::size_t gidx =
      (static_cast<std::size_t>(by) * static_cast<std::size_t>(st.gridW)) +
      static_cast<std::size_t>(bx);
  if (LazySeedBlock* existing = st.blockGrid[gidx].get(); existing != nullptr) {
    if (st.hasStop && lazyShouldStop(st)) {
      return nullptr;
    }
    return existing;
  }
  if (lazyShouldStop(st)) {
    return nullptr;
  }
  auto blkPtr = std::make_unique<LazySeedBlock>();
  LazySeedBlock& blk = *blkPtr;
  blk.y0 = by * LazyFloodState::kBlock;
  blk.x0 = bx * LazyFloodState::kBlock;
  blk.bh = std::min(blk.y0 + LazyFloodState::kBlock, st.height) - blk.y0;
  blk.bw = std::min(blk.x0 + LazyFloodState::kBlock, st.width) - blk.x0;
  const std::size_t n = static_cast<std::size_t>(blk.bw) * static_cast<std::size_t>(blk.bh);
  blk.eq.resize(n, 0);
  blk.vis.resize(n, 0);
  for (std::int32_t ly = 0; ly < blk.bh; ++ly) {
    const std::int32_t gy = blk.y0 + ly;
    std::uint8_t* eqRow = blk.eq.data() + static_cast<std::size_t>(ly) * static_cast<std::size_t>(blk.bw);
    for (std::int32_t lx = 0; lx < blk.bw; ++lx) {
      const Rgba8 p = (*st.readPixel)(blk.x0 + lx, gy);
      if (st.hasStop && lazyShouldStop(st)) {
        return nullptr;
      }
      if (pixelMatchesSeed(p, st.seedPx, st.opaqueOnly)) {
        eqRow[lx] = 1;
      }
    }
  }
  LazySeedBlock* raw = blkPtr.get();
  st.blockGrid[gidx] = std::move(blkPtr);
  st.activeBlocks.push_back(raw);
  return raw;
}

bool canEnterLazyPixel(LazyFloodState& st, std::int32_t x, std::int32_t y) {
  const LazySeedBlock* blk = getOrBuildBlock(st, y >> 6, x >> 6);
  if (blk == nullptr) {
    return false;
  }
  const std::size_t i = idx2d(x - blk->x0, y - blk->y0, blk->bw);
  return blk->eq[i] != 0 && blk->vis[i] == 0;
}

void markLazySpan(LazyFloodState& st, std::int32_t y, std::int32_t lx, std::int32_t rx) {
  const std::int32_t by = y >> 6;
  std::int32_t cx = lx;
  while (cx <= rx) {
    const std::int32_t bx = cx >> 6;
    LazySeedBlock* blk = getOrBuildBlock(st, by, bx);
    if (blk == nullptr) {
      return;
    }
    const std::int32_t segEnd = std::min(rx + 1, blk->x0 + blk->bw);
    const std::int32_t ly = y - blk->y0;
    std::uint8_t* visRow = blk->vis.data() + static_cast<std::size_t>(ly) * static_cast<std::size_t>(blk->bw);
    const std::int32_t start = cx - blk->x0;
    const std::int32_t len = segEnd - cx;
    std::fill_n(visRow + start, len, std::uint8_t{1});
    cx = segEnd;
  }
}

void dilateRowBool(std::span<const std::uint8_t> mask, std::int32_t width, std::int32_t y,
                   std::int32_t radius, std::vector<std::uint8_t>& tmp) noexcept {
  std::int32_t cnt = 0;
  const std::int32_t initEnd = std::min(radius + 1, width);
  for (std::int32_t x = 0; x < initEnd; ++x) {
    cnt += mask[idx2d(x, y, width)] != 0 ? 1 : 0;
  }
  for (std::int32_t x = 0; x < width; ++x) {
    tmp[idx2d(x, y, width)] = cnt > 0 ? 1 : 0;
    cnt -= (x - radius >= 0 && mask[idx2d(x - radius, y, width)] != 0) ? 1 : 0;
    cnt += (x + radius + 1 < width && mask[idx2d(x + radius + 1, y, width)] != 0) ? 1 : 0;
  }
}

void dilateColBool(std::span<const std::uint8_t> tmp, std::int32_t width, std::int32_t height,
                   std::int32_t x, std::int32_t radius, std::vector<std::uint8_t>& out) noexcept {
  std::int32_t cnt = 0;
  const std::int32_t initEnd = std::min(radius + 1, height);
  for (std::int32_t y = 0; y < initEnd; ++y) {
    cnt += tmp[idx2d(x, y, width)] != 0 ? 1 : 0;
  }
  for (std::int32_t y = 0; y < height; ++y) {
    out[idx2d(x, y, width)] = cnt > 0 ? 1 : 0;
    cnt -= (y - radius >= 0 && tmp[idx2d(x, y - radius, width)] != 0) ? 1 : 0;
    cnt += (y + radius + 1 < height && tmp[idx2d(x, y + radius + 1, width)] != 0) ? 1 : 0;
  }
}

void markMatchingMaskColor(const ImageView& img, std::span<const std::uint8_t> mask, Rgb8 col,
                           std::vector<std::uint8_t>& dst) noexcept {
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      const std::size_t i = idx2d(x, y, img.width);
      const Rgba8 p = img.at(x, y);
      if (mask[i] != 0 && p.a == 255 && p.r == col.r && p.g == col.g && p.b == col.b) {
        dst[i] = 1;
      }
    }
  }
}

void collectRimSamples(const ImageView& img, Rgba8 seedPx, SmartFillMode mode,
                       std::span<const std::uint8_t> coreMask,
                       std::span<const std::uint8_t> wideFlat, std::vector<Vec3d>& dp,
                       std::vector<double>& d2p) {
  const double sr = static_cast<double>(seedPx.r);
  const double sg = static_cast<double>(seedPx.g);
  const double sb = static_cast<double>(seedPx.b);
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      const std::size_t i = idx2d(x, y, img.width);
      if (!coreMask.empty() && coreMask[i] == 0) {
        continue;
      }
      const Rgba8 p = img.at(x, y);
      const bool okPx = mode == SmartFillMode::SameOpaque
                            ? (p.a == 255 && wideFlat[i] == 0 && !sameRgb(p, seedPx))
                            : (p.a >= 20 && !(p == seedPx));
      if (!okPx) {
        continue;
      }
      const double dx = sr - static_cast<double>(p.r);
      const double dy = sg - static_cast<double>(p.g);
      const double dz = sb - static_cast<double>(p.b);
      dp.push_back(Vec3d{.x = dx, .y = dy, .z = dz});
      d2p.push_back((dx * dx) + (dy * dy) + (dz * dz));
    }
  }
}

void tallySingleInkVotes(Rgba8 seedPx, Rgb8 ink, std::span<const Vec3d> dp,
                         std::span<const double> d2p, std::int64_t& support,
                         std::int64_t& contra) noexcept {
  const double kx = static_cast<double>(seedPx.r) - static_cast<double>(ink.r);
  const double ky = static_cast<double>(seedPx.g) - static_cast<double>(ink.g);
  const double kz = static_cast<double>(seedPx.b) - static_cast<double>(ink.b);
  const double dk = (kx * kx) + (ky * ky) + (kz * kz);
  if (dk <= 1e-6) {
    return;
  }
  const double kn = fsqrt(dk);
  const double minD2 = std::max(36.0, std::min(kStrong2, 0.16 * dk));
  const double supCap = 1.0 + (2.0 / kn);
  const double conFloor = 1.0 + (4.0 / kn);
  for (std::size_t p = 0; p < dp.size(); ++p) {
    const double along = (dp[p].x * kx) + (dp[p].y * ky) + (dp[p].z * kz);
    if (d2p[p] < minD2 || along <= 0.0) {
      continue;
    }
    const double ak = along / dk;
    if ((d2p[p] - (along * ak)) > kLineSlack2) {
      continue;
    }
    if (ak <= supCap) {
      ++support;
    } else if (ak > conFloor) {
      ++contra;
    }
  }
}

struct SeedSpan {
  std::int32_t y = 0;
  std::int32_t x0 = 0;
  std::int32_t x1 = 0;
};

std::pair<std::int32_t, std::int32_t> extendLazySeedSpan(LazyFloodState& st, std::int32_t y,
                                                         std::int32_t x) {
  const std::int32_t by = y >> 6;
  std::int32_t lx = x;
  while (lx > 0) {
    const std::int32_t nx = lx - 1;
    const LazySeedBlock* blk = getOrBuildBlock(st, by, nx >> 6);
    if (blk == nullptr) break;
    const std::size_t rowOff = static_cast<std::size_t>(y - blk->y0) * static_cast<std::size_t>(blk->bw);
    const std::uint8_t* eqRow = blk->eq.data() + rowOff;
    const std::uint8_t* visRow = blk->vis.data() + rowOff;
    std::int32_t cur = nx - blk->x0;
    while (cur >= 0 && eqRow[cur] != 0 && visRow[cur] == 0) {
      --cur;
    }
    const std::int32_t newLx = blk->x0 + cur + 1;
    if (newLx == lx) break;
    lx = newLx;
    if (cur >= 0) break;
  }
  std::int32_t rx = x;
  while (rx + 1 < st.width) {
    const std::int32_t nx = rx + 1;
    const LazySeedBlock* blk = getOrBuildBlock(st, by, nx >> 6);
    if (blk == nullptr) break;
    const std::size_t rowOff = static_cast<std::size_t>(y - blk->y0) * static_cast<std::size_t>(blk->bw);
    const std::uint8_t* eqRow = blk->eq.data() + rowOff;
    const std::uint8_t* visRow = blk->vis.data() + rowOff;
    std::int32_t cur = nx - blk->x0;
    while (cur < blk->bw && eqRow[cur] != 0 && visRow[cur] == 0) {
      ++cur;
    }
    const std::int32_t newRx = blk->x0 + cur - 1;
    if (newRx == rx) break;
    rx = newRx;
    if (cur < blk->bw) break;
  }
  return {lx, rx};
}

void scanLazySeedSpan(LazyFloodState& st, const SeedSpan& cur, std::vector<SeedSpan>& stack) {
  std::int32_t x = cur.x0;
  while (x <= cur.x1 && !st.stopped) {
    if (!canEnterLazyPixel(st, x, cur.y)) {
      ++x;
      continue;
    }
    const auto [lx, rx] = extendLazySeedSpan(st, cur.y, x);
    markLazySpan(st, cur.y, lx, rx);
    if (st.stopped) {
      return;
    }
    st.minY = std::min(st.minY, cur.y);
    st.maxY = std::max(st.maxY, cur.y);
    st.minX = std::min(st.minX, lx);
    st.maxX = std::max(st.maxX, rx);
    if (cur.y > 0) {
      stack.push_back(SeedSpan{cur.y - 1, lx, rx});
    }
    if (cur.y + 1 < st.height) {
      stack.push_back(SeedSpan{cur.y + 1, lx, rx});
    }
    x = rx + 1;
  }
}

void copyLazyBlockToMask(const LazySeedBlock& blk, RimMaskResult& out) noexcept {
  const std::int32_t rw = out.x1 - out.x0;
  const std::int32_t oy0 = std::max(blk.y0, out.y0);
  const std::int32_t oy1 = std::min(blk.y0 + blk.bh, out.y1);
  const std::int32_t ox0 = std::max(blk.x0, out.x0);
  const std::int32_t ox1 = std::min(blk.x0 + blk.bw, out.x1);
  for (std::int32_t y = oy0; y < oy1; ++y) {
    for (std::int32_t x = ox0; x < ox1; ++x) {
      if (blk.vis[idx2d(x - blk.x0, y - blk.y0, blk.bw)] != 0) {
        out.mask[idx2d(x - out.x0, y - out.y0, rw)] = 1;
      }
    }
  }
}

}  // namespace

std::vector<std::uint8_t> computeFlatMask(const ImageView& img, std::uint8_t minAlpha) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  std::vector<std::uint8_t> flat(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  for (std::int32_t y = 0; y < h; ++y) {
    for (std::int32_t x = 0; x < w; ++x) {
      const Rgba8 p = img.at(x, y);
      if (p.a < minAlpha) {
        continue;
      }
      if (x + 1 < w && img.at(x + 1, y) == p) {
        flat[idx2d(x, y, w)] = 1;
        flat[idx2d(x + 1, y, w)] = 1;
      }
      if (y + 1 < h && img.at(x, y + 1) == p) {
        flat[idx2d(x, y, w)] = 1;
        flat[idx2d(x, y + 1, w)] = 1;
      }
    }
  }
  return flat;
}

std::vector<std::uint8_t> dilateBool(std::span<const std::uint8_t> mask, std::int32_t width,
                                     std::int32_t height, std::int32_t radius) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (radius <= 0 || n == 0) {
    return std::vector<std::uint8_t>(mask.begin(), mask.end());
  }
  std::vector<std::uint8_t> tmp(n, 0);
  for (std::int32_t y = 0; y < height; ++y) {
    dilateRowBool(mask, width, y, radius, tmp);
  }
  // Row-major vertical sliding window (stride-1 inner loop -> 5-8x faster than column stride)
  std::vector<std::uint8_t> out(n, 0);
  std::vector<std::int32_t> colCnt(static_cast<std::size_t>(width), 0);
  const std::int32_t initEnd = std::min(radius + 1, height);
  for (std::int32_t y = 0; y < initEnd; ++y) {
    const std::uint8_t* row = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    for (std::int32_t x = 0; x < width; ++x) {
      colCnt[static_cast<std::size_t>(x)] += row[x] != 0 ? 1 : 0;
    }
  }
  for (std::int32_t y = 0; y < height; ++y) {
    std::uint8_t* oRow = out.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    const std::uint8_t* subRow =
        (y - radius >= 0)
            ? (tmp.data() + static_cast<std::size_t>(y - radius) * static_cast<std::size_t>(width))
            : nullptr;
    const std::uint8_t* addRow =
        (y + radius + 1 < height)
            ? (tmp.data() + static_cast<std::size_t>(y + radius + 1) * static_cast<std::size_t>(width))
            : nullptr;
    for (std::int32_t x = 0; x < width; ++x) {
      const std::int32_t c = colCnt[static_cast<std::size_t>(x)];
      if (c > 0) {
        oRow[x] = 1;
      }
      std::int32_t next = c;
      if (subRow != nullptr && subRow[x] != 0) --next;
      if (addRow != nullptr && addRow[x] != 0) ++next;
      colCnt[static_cast<std::size_t>(x)] = next;
    }
  }
  return out;
}

std::vector<std::uint8_t> computeWideFlatMask(const ImageView& img, std::int32_t coreR,
                                              std::int32_t dilateR, std::optional<Rgb8> skipRgb) {
  const std::int32_t w = img.width;
  const std::int32_t h = img.height;
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::uint8_t> wide(n, 0);
  const std::int32_t side = (2 * coreR) + 1;
  if (h < side || w < side) {
    return wide;
  }
  const std::vector<std::uint8_t> hOk = horizontalFlatRuns(img, coreR);
  std::vector<std::uint32_t> coreColors;
  const std::vector<std::uint8_t> core = verticalFlatCores(img, hOk, coreR, coreColors);
  const std::uint32_t skipCode = skipRgb.has_value() ? packRgb(*skipRgb) : 0xFFFFFFFFu;
  std::vector<std::uint8_t> cCore;
  for (const std::uint32_t code : coreColors) {
    if (skipRgb.has_value() && code == skipCode) {
      continue;
    }
    if (cCore.empty()) {
      cCore.assign(n, 0);
    } else {
      std::fill(cCore.begin(), cCore.end(), std::uint8_t{0});
    }
    const Rgb8 col = unpackRgb(code);
    markMatchingMaskColor(img, core, col, cCore);
    const std::vector<std::uint8_t> dil = dilateBool(cCore, w, h, dilateR);
    markMatchingMaskColor(img, dil, col, wide);
  }
  return wide;
}

Rgba8 resolveSeedPx(const ImageView& img, std::int32_t sx, std::int32_t sy, SmartFillMode mode,
                    std::span<const Rgb8> knownInks) {
  const Rgba8 rawSeed = img.at(sx, sy);
  if (hasMatchingCardinalNeighbor(img, sx, sy, rawSeed)) {
    return rawSeed;
  }
  if (mode == SmartFillMode::SameTransparent) {
    return resolveTransparentSeed(img, sx, sy, rawSeed);
  }
  if (mode == SmartFillMode::SameOpaque) {
    return resolveOpaqueSeed(img, sx, sy, rawSeed, knownInks);
  }
  return rawSeed;
}

std::vector<Rgb8> dedupKnownInks(std::span<const Rgb8> knownInks) {
  std::vector<Rgb8> out;
  for (const Rgb8 k : knownInks) {
    if (std::find(out.begin(), out.end(), k) == out.end()) {
      out.push_back(k);
      if (out.size() >= kMaxKnownInks) {
        break;
      }
    }
  }
  return out;
}

RimVotes rimVoteKnownInksTile(const ImageView& img, Rgba8 seedPx, SmartFillMode mode,
                              std::span<const Rgb8> knownInks,
                              std::span<const std::uint8_t> coreMask) {
  RimVotes votes;
  votes.support.assign(knownInks.size(), 0);
  votes.contra.assign(knownInks.size(), 0);
  if (knownInks.empty() || mode == SmartFillMode::Below ||
      (mode == SmartFillMode::SameTransparent && seedPx.a == 0)) {
    return votes;
  }
  const std::vector<std::uint8_t> wideFlat =
      mode == SmartFillMode::SameOpaque ? computeWideFlatMask(img) : std::vector<std::uint8_t>{};
  std::vector<Vec3d> dp;
  std::vector<double> d2p;
  collectRimSamples(img, seedPx, mode, coreMask, wideFlat, dp, d2p);
  if (dp.empty()) {
    return votes;
  }
  for (std::size_t idx = 0; idx < knownInks.size(); ++idx) {
    tallySingleInkVotes(seedPx, knownInks[idx], dp, d2p, votes.support[idx], votes.contra[idx]);
  }
  return votes;
}

std::vector<Rgb8> filterValidatedInks(std::span<const Rgb8> knownInks, const RimVotes& votes) {
  std::vector<Rgb8> kept;
  for (std::size_t i = 0; i < knownInks.size(); ++i) {
    if (votes.support[i] >= kRimMinSupport && votes.contra[i] < kRimContraBound) {
      kept.push_back(knownInks[i]);
    }
  }
  return kept;
}

std::optional<RimMaskResult> spanFloodSeedMatch(std::int32_t width, std::int32_t height,
                                                std::int32_t sx, std::int32_t sy, Rgba8 seedPx,
                                                bool opaqueOnly, const PixelReader& readPixel,
                                                const StopCheck& shouldStop) {
  if (sx < 0 || sx >= width || sy < 0 || sy >= height) {
    return std::nullopt;
  }
  const Rgba8 seedActual = readPixel(sx, sy);
  if ((static_cast<bool>(shouldStop) && shouldStop()) ||
      !pixelMatchesSeed(seedActual, seedPx, opaqueOnly)) {
    return std::nullopt;
  }
  const std::int32_t gridW = (width + LazyFloodState::kBlock - 1) / LazyFloodState::kBlock;
  const std::int32_t gridH = (height + LazyFloodState::kBlock - 1) / LazyFloodState::kBlock;
  LazyFloodState st{.width = width,
                    .height = height,
                    .gridW = gridW,
                    .gridH = gridH,
                    .seedPx = seedPx,
                    .opaqueOnly = opaqueOnly,
                    .readPixel = &readPixel,
                    .shouldStop = &shouldStop,
                    .hasStop = static_cast<bool>(shouldStop),
                    .stopped = false,
                    .blockGrid = std::vector<std::unique_ptr<LazySeedBlock>>(
                        static_cast<std::size_t>(gridW) * static_cast<std::size_t>(gridH)),
                    .activeBlocks = {},
                    .minY = sy,
                    .maxY = sy,
                    .minX = sx,
                    .maxX = sx};
  std::vector<SeedSpan> stack{{sy, sx, sx}};
  while (!stack.empty() && !st.stopped) {
    const SeedSpan cur = stack.back();
    stack.pop_back();
    scanLazySeedSpan(st, cur, stack);
  }
  if (st.stopped) {
    return std::nullopt;
  }
  RimMaskResult out;
  out.y0 = st.minY;
  out.y1 = st.maxY + 1;
  out.x0 = st.minX;
  out.x1 = st.maxX + 1;
  out.mask.assign(
      static_cast<std::size_t>(out.x1 - out.x0) * static_cast<std::size_t>(out.y1 - out.y0), 0);
  for (const LazySeedBlock* blk : st.activeBlocks) {
    copyLazyBlockToMask(*blk, out);
  }
  return out;
}

RimMaskResult computeRimMaskAndBbox(std::int32_t width, std::int32_t height, std::int32_t sx,
                                    std::int32_t sy, Rgba8 seedPx, SmartFillMode mode,
                                    const PixelReader& readPixel, const StopCheck& shouldStop) {
  const bool opaqueOnly = (mode == SmartFillMode::SameOpaque);
  const auto got =
      spanFloodSeedMatch(width, height, sx, sy, seedPx, opaqueOnly, readPixel, shouldStop);
  if (static_cast<bool>(shouldStop) && shouldStop()) {
    return RimMaskResult{};
  }
  if (!got.has_value()) {
    constexpr std::int32_t kFaintRadius = 24;
    RimMaskResult out;
    out.y0 = std::max(0, sy - kFaintRadius);
    out.y1 = std::min(height, sy + kFaintRadius + 1);
    out.x0 = std::max(0, sx - kFaintRadius);
    out.x1 = std::min(width, sx + kFaintRadius + 1);
    const std::size_t n =
        static_cast<std::size_t>(out.x1 - out.x0) * static_cast<std::size_t>(out.y1 - out.y0);
    out.mask.assign(n, 1);
    return out;
  }
  const std::int32_t ry0 = std::max(0, got->y0 - kRimVoteRadius);
  const std::int32_t ry1 = std::min(height, got->y1 + kRimVoteRadius);
  const std::int32_t rx0 = std::max(0, got->x0 - kRimVoteRadius);
  const std::int32_t rx1 = std::min(width, got->x1 + kRimVoteRadius);
  const std::int32_t rw = rx1 - rx0;
  const std::int32_t rh = ry1 - ry0;
  std::vector<std::uint8_t> iSub(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
  const std::int32_t gw = got->x1 - got->x0;
  for (std::int32_t y = got->y0; y < got->y1; ++y) {
    for (std::int32_t x = got->x0; x < got->x1; ++x) {
      iSub[idx2d(x - rx0, y - ry0, rw)] = got->mask[idx2d(x - got->x0, y - got->y0, gw)];
    }
  }
  RimMaskResult out;
  out.y0 = ry0;
  out.y1 = ry1;
  out.x0 = rx0;
  out.x1 = rx1;
  out.mask = dilateBool(iSub, rw, rh, kRimVoteRadius);
  return out;
}

std::vector<Vec3d> inkVectorsFromSeed(Rgba8 seedPx, std::span<const Rgb8> inks) {
  const double sr = static_cast<double>(seedPx.r);
  const double sg = static_cast<double>(seedPx.g);
  const double sb = static_cast<double>(seedPx.b);
  std::vector<Vec3d> kVecs;
  for (const Rgb8 k : inks) {
    const double kx = sr - static_cast<double>(k.r);
    const double ky = sg - static_cast<double>(k.g);
    const double kz = sb - static_cast<double>(k.b);
    if ((kx * kx) + (ky * ky) + (kz * kz) > 0.0) {
      kVecs.push_back(Vec3d{.x = kx, .y = ky, .z = kz});
    }
  }
  return kVecs;
}

}  // namespace sf::fill::smart
