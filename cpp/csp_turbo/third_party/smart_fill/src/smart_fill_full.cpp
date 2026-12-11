#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "smart_fill.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

class FlatImageTileSource final : public SmartTileSource {
 public:
  FlatImageTileSource(const ImageView& input, const ImageView& target)
      : input_(input), target_(target) {}

  [[nodiscard]] std::int32_t width() const noexcept override { return input_.width; }
  [[nodiscard]] std::int32_t height() const noexcept override { return input_.height; }

  [[nodiscard]] Result<ImageRgba8> readInputTile(std::int32_t tx, std::int32_t ty,
                                                 std::int32_t tileW, std::int32_t tileH) override {
    ImageRgba8 tile;
    tile.width = tileW;
    tile.height = tileH;
    tile.pixels.resize(static_cast<std::size_t>(tileW) * static_cast<std::size_t>(tileH));
    for (std::int32_t y = 0; y < tileH; ++y) {
      for (std::int32_t x = 0; x < tileW; ++x) {
        tile.at(x, y) = input_.at(tx + x, ty + y);
      }
    }
    return tile;
  }

  [[nodiscard]] Result<std::optional<ImageRgba8>> readTargetTile(std::int32_t tx, std::int32_t ty,
                                                                 std::int32_t tileW,
                                                                 std::int32_t tileH) override {
    if (target_.data == nullptr) {
      return std::optional<ImageRgba8>{std::nullopt};
    }
    ImageRgba8 tile;
    tile.width = tileW;
    tile.height = tileH;
    tile.pixels.resize(static_cast<std::size_t>(tileW) * static_cast<std::size_t>(tileH));
    for (std::int32_t y = 0; y < tileH; ++y) {
      for (std::int32_t x = 0; x < tileW; ++x) {
        tile.at(x, y) = target_.at(tx + x, ty + y);
      }
    }
    return std::optional<ImageRgba8>{std::move(tile)};
  }

 private:
  ImageView input_;
  ImageView target_;
};

class FlatImageTileSink final : public SmartTileSink {
 public:
  explicit FlatImageTileSink(ImageRgba8& dst) : dst_(dst) {}

  [[nodiscard]] Result<void> writeTile(std::int32_t tx, std::int32_t ty, const ImageRgba8& pixels,
                                       std::span<const double> /*wF*/,
                                       std::span<const double> /*aInkF*/,
                                       std::span<const double> /*cov*/) override {
    for (std::int32_t y = 0; y < pixels.height; ++y) {
      for (std::int32_t x = 0; x < pixels.width; ++x) {
        dst_.at(tx + x, ty + y) = pixels.at(x, y);
      }
    }
    return {};
  }

 private:
  ImageRgba8& dst_;
};

ImageRgba8 copyImageView(const ImageView& src) {
  ImageRgba8 copy{src.width, src.height,
                  std::vector<Rgba8>(static_cast<std::size_t>(src.width) *
                                     static_cast<std::size_t>(src.height))};
  for (std::int32_t y = 0; y < src.height; ++y) {
    for (std::int32_t x = 0; x < src.width; ++x) {
      const Rgba8 p = src.at(x, y);
      copy.at(x, y) = p.a == 0 ? Rgba8{0, 0, 0, 0} : p;
    }
  }
  return copy;
}

std::vector<Rgb8> validateFullInks(const ImageView& inputImg, std::int32_t sx, std::int32_t sy,
                                   Rgba8 seedPx, const SmartFillOptions& options) {
  std::vector<Rgb8> candInks = dedupKnownInks(options.knownInks);
  if (candInks.empty() || options.mode == SmartFillMode::Below ||
      (options.mode != SmartFillMode::SameOpaque && seedPx.a == 0)) {
    return candInks;
  }
  const std::int32_t w = inputImg.width;
  const std::int32_t h = inputImg.height;
  const RimMaskResult rim =
      computeRimMaskAndBbox(w, h, sx, sy, seedPx, options.mode,
                            [&](std::int32_t x, std::int32_t y) { return inputImg.at(x, y); });
  const std::int32_t h1V = options.mode == SmartFillMode::SameOpaque ? kStage1OpaqueHalo : 5;
  const std::int32_t py0 = std::max(0, rim.y0 - h1V);
  const std::int32_t py1 = std::min(h, rim.y1 + h1V);
  const std::int32_t px0 = std::max(0, rim.x0 - h1V);
  const std::int32_t px1 = std::min(w, rim.x1 + h1V);
  const std::int32_t pw = px1 - px0;
  const std::int32_t ph = py1 - py0;
  const std::int32_t rw = rim.x1 - rim.x0;
  std::vector<std::uint8_t> core(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
  for (std::int32_t y = rim.y0; y < rim.y1; ++y) {
    for (std::int32_t x = rim.x0; x < rim.x1; ++x) {
      core[idx2d(x - px0, y - py0, pw)] = rim.mask[idx2d(x - rim.x0, y - rim.y0, rw)];
    }
  }
  const RimVotes votes = rimVoteKnownInksTile(subView(inputImg, px0, py0, pw, ph), seedPx,
                                              options.mode, candInks, core);
  return filterValidatedInks(candInks, votes);
}

CoverageStage3Result runStage2And3Full(const UnmixResult& um, std::int32_t w, std::int32_t h,
                                       std::int32_t sx, std::int32_t sy, std::int32_t gap,
                                       SmartFillTrace* trace, SmartFillCounts* counts) {
  const std::vector<std::int8_t> lab0 = computeRegions(um.h8, w, h, sx, sy, um.bgO, gap, trace);
  const std::vector<std::int8_t> labFlood = orderedFlood(um.h8, lab0, w, h, trace);
  if (counts != nullptr) {
    ++counts->orderedFloodCalls;
  }
  CoverageStage3Result res = computeCoverageStage3(um.h8, lab0, labFlood, w, h);
  const SoftBrushCovBox softCov = computeSoftBrushCoverage(um.h8, lab0, labFlood, w, h);
  applySoftBrushCoverageToTile(res.coverage, softCov, 0, 0, 0, 0, w, h);
  return res;
}

}  // namespace

ImageRgba8 runSmartFillFull(const ImageView& inputImg, std::int32_t sx, std::int32_t sy,
                            const SmartFillOptions& options, const ImageView& targetImg,
                            SmartFillTrace* trace, SmartFillCounts* counts) {
  const std::int32_t w = inputImg.width;
  const std::int32_t h = inputImg.height;
  if (w <= 0 || h <= 0 || sx < 0 || sx >= w || sy < 0 || sy >= h) {
    return copyImageView(inputImg);
  }
  const Rgba8 seedPx = resolveSeedPx(inputImg, sx, sy, options.mode, options.knownInks);
  const std::vector<Rgb8> validatedInks = validateFullInks(inputImg, sx, sy, seedPx, options);
  UnmixResult um =
      unmixTile(inputImg, seedPx, options.mode, validatedInks, {}, true, {}, options.tolerance);
  if (trace != nullptr) {
    trace->originX = 0;
    trace->originY = 0;
  }
  CoverageStage3Result st3 = runStage2And3Full(um, w, h, sx, sy, options.gap, trace, counts);
  if (um.info.has_value()) {
    const TileCoreBox fullBox{.py0 = 0,
                              .px0 = 0,
                              .coreY0 = 0,
                              .coreY1 = h,
                              .coreX0 = 0,
                              .coreX1 = w,
                              .infoY0 = 0,
                              .infoX0 = 0};
    std::vector<StrengthRecord> recs = extractStrengthRecordsTile(st3.secs, *um.info, fullBox);
    const std::vector<FoundStrength> found =
        solveStrengthFromRecords(std::move(recs), um.info->seedRgb);
    if (!found.empty()) {
      StrengthTileOut applied = applyStrengthTile(um.wF, um.aInkF, *um.info, found, w, h);
      um.wF = std::move(applied.wF);
      um.aInkF = std::move(applied.aInkF);
      um.h8 = std::move(applied.h8);
      st3 = runStage2And3Full(um, w, h, sx, sy, options.gap, trace, counts);
    }
  }
  const CompositeParams cp{
      .mode = options.mode,
      .seedPx = seedPx,
      .fillColor = options.fillColor,
      .erase = options.erase,
      .opacity = options.opacity,
      .targetSeedPx = targetImg.data != nullptr ? targetImg.at(sx, sy) : Rgba8{0, 0, 0, 0}};
  return compositeLayer(inputImg, targetImg, um.wF, um.aInkF, st3.coverage, cp);
}

ImageRgba8 runSmartFillTiledImage(const ImageView& inputImg, std::int32_t sx, std::int32_t sy,
                                  const SmartFillOptions& options, const ImageView& targetImg,
                                  SmartFillTrace* trace, SmartFillCounts* counts) {
  ImageRgba8 out;
  if (options.mode == SmartFillMode::Below) {
    out = targetImg.data != nullptr
              ? copyImageView(targetImg)
              : ImageRgba8{inputImg.width, inputImg.height,
                           std::vector<Rgba8>(static_cast<std::size_t>(inputImg.width) *
                                                  static_cast<std::size_t>(inputImg.height),
                                              Rgba8{0, 0, 0, 0})};
  } else {
    out = copyImageView(inputImg);
  }
  FlatImageTileSource src(inputImg, targetImg);
  FlatImageTileSink sink(out);
  const Result<void> res = runSmartFillTiled(src, sink, sx, sy, options, nullptr, trace, counts);
  (void)res;
  return out;
}

}  // namespace sf::fill::smart
