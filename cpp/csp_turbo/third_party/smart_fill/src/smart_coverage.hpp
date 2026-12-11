#pragma once

// Stage 3b of Smart Fill v6: boundary loop tracing, unconditionally local corner closing
// (kMostReach = 22 px), bounded hole-loop safeguard, exact zero-drift Q28 polygon rasterizer,
// interior-clear O-pocket guard, and zero-leak 1-bit pinched-corner absorption.

#include <cstdint>
#include <span>
#include <vector>

#include "smart_math.hpp"
#include "smart_sections.hpp"

namespace sf::fill::smart {

struct CoverageStage3Result {
  std::vector<double> coverage;
  std::vector<Section> secs;
};

// Add one polygon edge into an associative int64 Q28 signed-area buffer of shape
// `rows x stride` (where `stride >= width + 2`).
void edgeQ28(std::span<std::int64_t> acc, std::int32_t stride, std::int32_t rows, double x0,
             double y0, double x1, double y1) noexcept;

// Exact polygon coverage via associative int64 Q28 cumsum (zero drift across tile cuts).
[[nodiscard]] std::vector<double> polygonCoverageQ28(std::span<const std::vector<Point2d>> polys,
                                                     std::int32_t width, std::int32_t height);

// Absorb sealed dead-end diagonally-pinched 1-px binary corner paths into I (Fix 1 Controls A-O).
void absorbPinchedCorners(std::span<double> cov, std::span<const std::uint8_t> h8,
                          std::span<const std::int8_t> lab0, std::int32_t width,
                          std::int32_t height);

// Run Stage 3 strictly locally on a buffer (byte-exact with kCovHalo = 76 px).
[[nodiscard]] CoverageStage3Result computeCoverageStage3(std::span<const std::uint8_t> h8,
                                                         std::span<const std::int8_t> lab0,
                                                         std::span<const std::int8_t> labFlood,
                                                         std::int32_t width, std::int32_t height,
                                                         CanvasEdges edges = {});

// Same as computeCoverageStage3, reusing worker-local Stage3Scratch (output written to scratch.cov).
void computeCoverageStage3Into(std::span<const std::uint8_t> h8,
                               std::span<const std::int8_t> lab0,
                               std::span<const std::int8_t> labFlood, std::int32_t width,
                               std::int32_t height, CanvasEdges edges, Stage3Scratch& scratch,
                               bool needSecs = false);

struct SoftBrushCovBox {
  std::int32_t x0 = 0;
  std::int32_t y0 = 0;
  std::int32_t w = 0;
  std::int32_t h = 0;
  std::vector<float> cov;  // w * h: [0, 1] inside soft domain, -1 outside

  [[nodiscard]] bool empty() const noexcept { return cov.empty() || w <= 0 || h <= 0; }
};

// Computes D4-symmetric, tile-invariant h8^2-weighted geodesic feathering for wide super-soft
// translucent brush walls (e.g. airbrush / Gaussian blur strokes >= 18 px thick with no h8==255
// core). Returns an empty SoftBrushCovBox immediately (< 0.05 ms) when no wide super-soft wall
// is present; otherwise allocates ONLY over the tight bounding box of the soft brush stroke.
[[nodiscard]] SoftBrushCovBox computeSoftBrushCoverage(std::span<const std::uint8_t> h8,
                                                       std::span<const std::int8_t> lab0,
                                                       std::span<const std::int8_t> labFlood,
                                                       std::int32_t width, std::int32_t height);

inline void applySoftBrushCoverageToTile(std::span<double> tileCov,
                                         const SoftBrushCovBox& softBox, std::int32_t boxAx0,
                                         std::int32_t boxAy0, std::int32_t tx, std::int32_t ty,
                                         std::int32_t tw, std::int32_t th) noexcept {
  if (softBox.empty()) {
    return;
  }
  const std::int32_t sx0 = boxAx0 + softBox.x0;
  const std::int32_t sy0 = boxAy0 + softBox.y0;
  const std::int32_t sx1 = sx0 + softBox.w;
  const std::int32_t sy1 = sy0 + softBox.h;
  const std::int32_t ovX0 = std::max(tx, sx0);
  const std::int32_t ovY0 = std::max(ty, sy0);
  const std::int32_t ovX1 = std::min(tx + tw, sx1);
  const std::int32_t ovY1 = std::min(ty + th, sy1);
  if (ovX0 >= ovX1 || ovY0 >= ovY1) {
    return;
  }
  const std::int32_t len = ovX1 - ovX0;
  for (std::int32_t y = ovY0; y < ovY1; ++y) {
    const float* srcRow = softBox.cov.data() +
                          (static_cast<std::size_t>(y - sy0) * static_cast<std::size_t>(softBox.w)) +
                          static_cast<std::size_t>(ovX0 - sx0);
    double* dstRow = tileCov.data() +
                     (static_cast<std::size_t>(y - ty) * static_cast<std::size_t>(tw)) +
                     static_cast<std::size_t>(ovX0 - tx);
    for (std::int32_t x = 0; x < len; ++x) {
      const float sv = srcRow[x];
      if (sv >= 0.0f) {
        dstRow[x] = static_cast<double>(sv);
      }
    }
  }
}

}  // namespace sf::fill::smart
