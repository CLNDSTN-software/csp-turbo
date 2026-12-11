#pragma once

// Stage 3a: Tile-local canonical map-reduce pixel-only ink strength estimator (Path D only).

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "smart_math.hpp"
#include "smart_sections.hpp"
#include "smart_unmix.hpp"

namespace sf::fill::smart {

struct DealiasRow {
  double yv = 0.0;
  double gv = 0.0;
  double massU = 0.0;
};

struct StrengthSample {
  std::int32_t keyX = 0;
  std::int32_t keyY = 0;
  std::int32_t keyZ = 0;
  std::int32_t span = 0;
  double rawRel = 0.0;
  double locRel = 0.0;
  double slope = 0.0;
  double massU = 0.0;
  std::vector<double> rList;
  double seenV = 0.0;
};

struct StrengthRecord {
  std::int32_t isRow = 0;
  std::int32_t gLine = 0;
  std::int32_t gLo = 0;
  std::optional<DealiasRow> dealias;
  std::optional<StrengthSample> sample;
};

struct FoundStrength {
  Vec3d unitDir{};
  double p0 = 0.0;
};

struct StrengthTileOut {
  std::vector<double> wF;
  std::vector<double> aInkF;
  std::vector<std::uint8_t> h8;
};

struct TileCoreBox {
  std::int32_t py0 = 0;
  std::int32_t px0 = 0;
  std::int32_t coreY0 = 0;
  std::int32_t coreY1 = 0;
  std::int32_t coreX0 = 0;
  std::int32_t coreX1 = 0;
  std::int32_t infoY0 = 0;
  std::int32_t infoX0 = 0;
};

[[nodiscard]] std::vector<StrengthRecord> extractStrengthRecordsTile(std::span<const Section> secs,
                                                                     const PixelOnlyInfo& info,
                                                                     const TileCoreBox& box);

[[nodiscard]] std::vector<FoundStrength> solveStrengthFromRecords(
    std::vector<StrengthRecord> records, Vec3d seedRgb);

[[nodiscard]] StrengthTileOut applyStrengthTile(std::span<const double> wF,
                                                std::span<const double> aInkF,
                                                const PixelOnlyInfo& info,
                                                std::span<const FoundStrength> found,
                                                std::int32_t tileW, std::int32_t tileH,
                                                std::int32_t y0 = 0, std::int32_t x0 = 0);

}  // namespace sf::fill::smart
