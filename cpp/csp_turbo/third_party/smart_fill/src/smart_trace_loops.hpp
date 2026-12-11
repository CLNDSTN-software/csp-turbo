#pragma once

// Stage 3b boundary loop tracing, unconditionally local corner closing (kMostReach = 22 px),
// and bounded interior hole-loop safeguard (Fix 5).

#include <cstdint>
#include <span>
#include <vector>

#include "smart_math.hpp"
#include "smart_sections.hpp"

namespace sf::fill::smart {

[[nodiscard]] std::vector<std::vector<Point2d>> tracePolygons(
    std::span<const std::uint8_t> free, std::span<const std::uint8_t> inside,
    std::span<const std::int32_t> colOf, std::span<const std::int32_t> rowOf,
    std::span<const Section> secs, std::int32_t width, std::int32_t height);

[[nodiscard]] std::vector<std::vector<Point2d>> tracePolygonsWithScratch(
    std::span<const std::uint8_t> free, std::span<const std::uint8_t> inside,
    std::span<const std::int32_t> colOf, std::span<const std::int32_t> rowOf,
    std::span<const Section> secs, std::int32_t width, std::int32_t height,
    Stage3Scratch& scratch, std::span<const std::uint8_t> h8 = {},
    std::span<const std::int8_t> lab0 = {});

}  // namespace sf::fill::smart
