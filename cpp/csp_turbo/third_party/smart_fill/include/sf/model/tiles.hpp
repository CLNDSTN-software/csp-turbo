#pragma once

#include <cstdint>

namespace sf {

inline constexpr std::int32_t kTileSize = 256;

[[nodiscard]] constexpr std::int64_t tilesAcross(std::int64_t pixels) noexcept {
    return (pixels + kTileSize - 1) / kTileSize;
}

}  // namespace sf
