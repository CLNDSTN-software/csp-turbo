#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace sf {

inline constexpr std::size_t kChannels = 4;
inline constexpr std::size_t kAlpha = 3;

using Pixel = std::array<std::uint32_t, kChannels>;

class StraightPixel {
public:
    constexpr StraightPixel() noexcept = default;
    constexpr StraightPixel(std::uint32_t red, std::uint32_t green, std::uint32_t blue,
                            std::uint32_t alpha) noexcept
        : channels_{red, green, blue, alpha} {}

    [[nodiscard]] constexpr std::uint32_t operator[](std::size_t channel) const noexcept {
        return channels_[channel];
    }
    constexpr bool operator==(const StraightPixel&) const noexcept = default;

private:
    std::array<std::uint32_t, kChannels> channels_{};
};

[[nodiscard]] constexpr std::uint32_t div255(std::uint32_t x) noexcept {
    return (x + 128 + ((x + 128) >> 8)) >> 8;
}

[[nodiscard]] constexpr StraightPixel straight(const Pixel& pixel) noexcept {
    const std::uint32_t alpha = pixel[kAlpha];
    if (alpha == 0) return StraightPixel{};
    const auto colour = [&pixel, alpha](std::size_t c) {
        return ((pixel[c] * 510U) + alpha) / (2U * alpha);
    };
    return StraightPixel{colour(0), colour(1), colour(2), alpha};
}

[[nodiscard]] constexpr Pixel premultiplied(const StraightPixel& pixel) noexcept {
    const std::uint32_t alpha = pixel[kAlpha];
    return Pixel{div255(pixel[0] * alpha), div255(pixel[1] * alpha), div255(pixel[2] * alpha), alpha};
}

}  // namespace sf
