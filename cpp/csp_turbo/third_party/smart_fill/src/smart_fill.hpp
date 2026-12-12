#pragma once

// Public internal engine API for Smart Fill v6 (full-canvas oracle and demand-driven COV_HALO=76
// tiled runner with optional Stage 2 trace and JobContext cancellation).

#include <cstdint>
#include <span>
#include <vector>

#include "sf/compositor/region.hpp"
#include "sf/foundation/jobs.hpp"
#include "sf/foundation/result.hpp"
#include "sf/model/tiles.hpp"

#include "smart_composite.hpp"
#include "smart_coverage.hpp"
#include "smart_math.hpp"
#include "smart_regions.hpp"
#include "smart_strength.hpp"
#include "smart_unmix.hpp"

namespace sf::fill::smart {

struct SmartFillOptions {
  SmartFillMode mode = SmartFillMode::SameTransparent;
  Rgb8 fillColor{};
  bool erase = false;
  double opacity = 1.0;
  std::int32_t tolerance = 0;  // Tenths of a percent (0..1000); 0 = exact Smart Fill v6.
  std::int32_t gap = 0;        // 0 = pure v6; >0 = square-core dam on zeroM.
  std::int32_t scale = 0;      // -64..64; 0 = pure v6 (used by PR B wiring).
  RegionScale scaleMode = RegionScale::Square;
  std::span<const Rgb8> knownInks{};  // Up to kMaxKnownInks = 8.
  std::int32_t tileSize = kTileSize;  // 256 in production; 16/29/32/64 in invariance tests.
};

struct SmartFillCounts {
  std::uint64_t rimTiles = 0;
  std::uint64_t unmixTiles = 0;
  std::uint64_t stage3Tiles = 0;
  std::uint64_t orderedFloodCalls = 0;
  std::uint64_t tilesRead = 0;
  std::uint64_t tilesWritten = 0;
  std::uint64_t peakCachedInputTiles = 0;
  std::uint64_t peakCachedUnmixTiles = 0;
};

// Demand-driven tile reader for `runSmartFillTiled` (returns straight RGBA8 tile data of size
// `tileW * tileH` for the tile with top-left `(tx, ty)`).
class SmartTileSource {
 public:
  virtual ~SmartTileSource() = default;
  [[nodiscard]] virtual std::int32_t width() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t height() const noexcept = 0;
  [[nodiscard]] virtual Result<ImageRgba8> readInputTile(std::int32_t tx, std::int32_t ty,
                                                         std::int32_t tileW,
                                                         std::int32_t tileH) = 0;
  [[nodiscard]] virtual Result<std::optional<ImageRgba8>> readTargetTile(std::int32_t /*tx*/,
                                                                         std::int32_t /*ty*/,
                                                                         std::int32_t /*tileW*/,
                                                                         std::int32_t /*tileH*/) {
    return std::optional<ImageRgba8>{std::nullopt};
  }
  // Optional selection bound: returns Alpha8 coverage of size `tileW * tileH` where 0 marks
  // pixels outside the selection (hard walls in Stage 1/2), or std::nullopt when every pixel in
  // the tile is selected (unbounded / full coverage).
  [[nodiscard]] virtual Result<std::optional<std::vector<std::uint8_t>>> readBoundTile(
      std::int32_t /*tx*/, std::int32_t /*ty*/, std::int32_t /*tileW*/, std::int32_t /*tileH*/) {
    return std::optional<std::vector<std::uint8_t>>{std::nullopt};
  }
  // Optional interactive barrier/opening override tile for retro-active unfill (Close Off / Let Through):
  // 0 = untouched, 1 = solid virtual dam (h8=255, wF=0, aInkF=0), 2 = virtual opening (h8=0, wF=1, aInkF=0),
  // 3..254 = subpixel centerline dam edge (solid Stage-2 barrier h8=255; Stage-3 near-side coverage = (v-2)/253.0).
  [[nodiscard]] virtual Result<std::optional<std::vector<std::uint8_t>>> readOverrideTile(
      std::int32_t /*tx*/, std::int32_t /*ty*/, std::int32_t /*tileW*/, std::int32_t /*tileH*/) {
    return std::optional<std::vector<std::uint8_t>>{std::nullopt};
  }
};

// Staged tile writer receiving only active tiles touched by Stage 4.
// Contract: implementations stage writes (e.g. into PreparedTiles) and commit them only when
// `runSmartFillTiled` returns OK; on cancellation or any error, `runSmartFillTiled` calls
// `discard()` before returning non-OK so no partial result becomes visible.
class SmartTileSink {
 public:
  virtual ~SmartTileSink() = default;
  [[nodiscard]] virtual Result<void> writeTile(std::int32_t tx, std::int32_t ty,
                                               const ImageRgba8& pixels, std::span<const double> wF,
                                               std::span<const double> aInkF,
                                               std::span<const double> cov) = 0;
  virtual void discard() {}
  // When false, runSmartFillTiled skips RGBA compositeLayer() and passes an empty pixels buffer
  // (with valid width/height) alongside wF, aInkF, and cov. Default true for full compositing parity.
  [[nodiscard]] virtual bool wantsComposite() const noexcept { return true; }
};

// Full-canvas Smart Fill v6 execution (oracle / reference path).
[[nodiscard]] ImageRgba8 runSmartFillFull(const ImageView& inputImg, std::int32_t sx,
                                          std::int32_t sy, const SmartFillOptions& options,
                                          const ImageView& targetImg = {},
                                          SmartFillTrace* trace = nullptr,
                                          SmartFillCounts* counts = nullptr);

// Demand-driven tiled Smart Fill v6 execution over a tile source and sink (byte-identical to
// `runSmartFillFull` for any tileSize >= 1).
[[nodiscard]] Result<void> runSmartFillTiled(SmartTileSource& source, SmartTileSink& sink,
                                             std::int32_t sx, std::int32_t sy,
                                             const SmartFillOptions& options,
                                             JobContext* job = nullptr,
                                             SmartFillTrace* trace = nullptr,
                                             SmartFillCounts* counts = nullptr);

// Convenience flat-image wrapper around `runSmartFillTiled` for parity & invariance tests.
[[nodiscard]] ImageRgba8 runSmartFillTiledImage(const ImageView& inputImg, std::int32_t sx,
                                                std::int32_t sy, const SmartFillOptions& options,
                                                const ImageView& targetImg = {},
                                                SmartFillTrace* trace = nullptr,
                                                SmartFillCounts* counts = nullptr);

// Releases pooled Stage-3 scratch buffers cleanly (safe to call on DLL hot-unload).
void clearSmartFillScratchPool() noexcept;

}  // namespace sf::fill::smart
