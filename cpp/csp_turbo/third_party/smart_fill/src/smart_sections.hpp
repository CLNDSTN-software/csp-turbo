#pragma once

// Stage 3a/3b cross-section extraction, valley/wall-divider splitting, linking, 3-column
// hairline de-aliasing, curved-normal uncurving, and corner-safe Savitzky-Golay smoothing.

#include <cstdint>
#include <span>
#include <vector>

#include "smart_math.hpp"

namespace sf::fill::smart {

struct Section {
  std::int32_t line = 0;
  std::int32_t lo = 0;
  std::int32_t hi = 0;
  std::int64_t mass = 0;
  double centre = 0.0;
  double rawCentre = 0.0;
  double var = 0.0;
  std::int32_t supp = 0;
  std::int8_t side = 0;
  bool row = false;
  bool ok = true;
  bool bent = false;
  bool mirrored = false;
  bool hasOCut = false;
  std::int32_t oCutLo = 0;
  std::int32_t oCutHi = 0;
  double tailWeight = 0.0;
  std::int32_t tailK = 0;  // relative to lo (iIdx - subLo)
  double slope = 0.0;
  double localMad = 0.0;
  std::int32_t prev = -1;
  std::int32_t next = -1;
  std::int32_t rawPrev = -1;
  std::int32_t rawNext = -1;

  [[nodiscard]] Point2d point() const noexcept {
    return row ? Point2d{.x = centre, .y = static_cast<double>(line)}
               : Point2d{.x = static_cast<double>(line), .y = centre};
  }
};

struct CanvasEdges {
  bool top = true;
  bool bottom = true;
  bool left = true;
  bool right = true;
};

struct ExtractedSections {
  std::vector<Section> okSecs;     // Compact ok sections with prev/next indices into okSecs.
  std::vector<std::uint8_t> free;  // (lab0 == 0) & ~colSure & ~rowSure
};

// Reusable per-worker workspace for Stage 3 (eliminates repeated >= 512 KB VirtualAlloc thrash).
struct Stage3Scratch {
  // Copy buffers for tile + halo
  std::vector<std::uint8_t> subH8;
  std::vector<std::int8_t> subLab0;
  std::vector<std::int8_t> subLabFl;
  // Stage 3a section extraction buffers
  std::vector<std::uint8_t> h8T;
  std::vector<std::int8_t> lab0T;
  std::vector<std::uint16_t> colMass;
  std::vector<std::uint16_t> rowMass;
  std::vector<std::uint8_t> colSure;
  std::vector<std::uint8_t> rowSure;
  std::vector<std::int32_t> colLineOff;
  std::vector<std::int32_t> rowLineOff;
  std::vector<Section> pool;
  std::vector<Section> lineSecs;
  std::vector<Section> okSecs;
  std::vector<std::uint8_t> free;
  // Stage 3b label/loop/coverage buffers
  std::vector<std::int8_t> lab;
  std::vector<std::int32_t> colOf;
  std::vector<std::int32_t> rowOf;
  std::vector<std::uint8_t> inside;
  std::vector<std::uint8_t> beside;
  std::vector<std::uint8_t> edgeMask;
  std::vector<std::size_t> activeVerts;
  std::vector<std::int64_t> acc;
  std::vector<std::uint8_t> touchedRows;
  std::vector<double> cov;
};

[[nodiscard]] ExtractedSections buildSmoothedSections(std::span<const std::uint8_t> h8,
                                                      std::span<const std::int8_t> lab0,
                                                      std::int32_t width, std::int32_t height,
                                                      CanvasEdges edges);

void buildSmoothedSectionsInPlace(std::span<const std::uint8_t> h8,
                                  std::span<const std::int8_t> lab0, std::int32_t width,
                                  std::int32_t height, CanvasEdges edges, Stage3Scratch& scratch);

// Internal Stage 3b linking, de-aliasing, curved-normal uncurving, compaction, and smoothing.
[[nodiscard]] std::vector<Section> linkAndSmoothSections(
    std::vector<Section>& pool, const std::vector<std::vector<std::int32_t>>& colsByLine,
    const std::vector<std::vector<std::int32_t>>& rowsByLine, std::span<const std::uint8_t> h8,
    std::int32_t width);

void linkAndSmoothSectionsCsr(std::vector<Section>& pool, std::span<const std::int32_t> colsOff,
                              std::span<const std::int32_t> rowsOff,
                              std::span<const std::uint8_t> h8, std::int32_t width,
                              std::vector<Section>& okSecsOut);

}  // namespace sf::fill::smart
