#pragma once

// Stage 4 of Smart Fill v6: Spec §3 unified premultiplied write rule, Q16 same-opaque
// compositing, integer Destination-Over, semi-transparent refill (Fix 9), erase, and Lock
// transparency amount-tile generation.

#include <cstdint>
#include <span>
#include <vector>

#include "smart_math.hpp"
#include "smart_unmix.hpp"

namespace sf::fill::smart {

struct CompositeParams {
  SmartFillMode mode = SmartFillMode::SameTransparent;
  Rgba8 seedPx{};
  Rgb8 fillColor{};
  bool erase = false;
  double opacity = 1.0;
  Rgba8 targetSeedPx{};  // Target pixel at global seed (used when mode == Below && target present).
};

// Composite one tile or full image in straight RGBA8. Untouched pixels (wRep <= 0) keep their
// exact input bytes (or clear {0,0,0,0} when mode == Below with no target).
[[nodiscard]] ImageRgba8 compositeLayer(const ImageView& inputImg, const ImageView& targetImg,
                                        std::span<const double> wF, std::span<const double> aInkF,
                                        std::span<const double> cov, const CompositeParams& params);

// Compute per-pixel Alpha8 amounts for Lock transparency (`roundEven(wRep * 255.0)`).
[[nodiscard]] std::vector<std::uint8_t> computeLockAlphaAmounts(std::span<const double> wF,
                                                                std::span<const double> aInkF,
                                                                std::span<const double> cov,
                                                                SmartFillMode mode, double opacity);

// Convert between straight RGBA8 and premultiplied Rgba8Premultiplied pixel arrays via pixels.hpp.
[[nodiscard]] std::vector<Pixel> straightImageToPm8(const ImageView& img);
[[nodiscard]] ImageRgba8 pm8PixelsToStraightImage(std::span<const Pixel> pm, std::int32_t width,
                                                  std::int32_t height);

}  // namespace sf::fill::smart
