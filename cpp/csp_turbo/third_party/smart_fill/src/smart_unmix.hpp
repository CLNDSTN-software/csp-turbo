#pragma once

// Stages 0 and 1 of Smart Fill v6: seed background resolution, localized commutative rim
// validation, wide-flat wall detection, 4-pass 3x3 ray propagation, and unified unmix (Paths A-D).

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "smart_math.hpp"

namespace sf::fill::smart {

enum class SmartFillMode : std::uint8_t {
  Below,            // Reference on separate layer(s); paint onto target layer.
  SameTransparent,  // Transparent layer with line art on same layer (fresh or refill).
  SameOpaque,       // Flattened opaque canvas (paper + ink on same layer).
};

struct EndmemberCand {
  Vec3d vec{};
  bool isInk = false;
};

struct TwoEndmemberSolution {
  EndmemberCand c1{};
  EndmemberCand c2{};
  double a1 = 0.0;
  double a2 = 0.0;
  double resid2 = 0.0;
};

struct MixPairEntry {
  std::int32_t y = 0;
  std::int32_t x = 0;
  Vec3d ink1{};
  Vec3d ink2{};
  double share1 = 0.0;
  double share2 = 0.0;
};

// Pixel-only opaque unmix metadata consumed by Stage 3a strength map-reduce (Path D only).
struct PixelOnlyInfo {
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::vector<double> aF;
  std::vector<double> bestD;
  std::vector<Vec3d> inkBest;
  std::vector<std::uint8_t> one;
  Vec3d seedRgb{};
  std::vector<MixPairEntry> pairs;
};

struct UnmixResult {
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::vector<double> wF;
  std::vector<double> aInkF;
  std::vector<std::uint8_t> h8;
  std::vector<std::uint8_t> bgO;  // Empty when no wide-flat on-ray background exists.
  std::optional<PixelOnlyInfo> info;
};

struct RimMaskResult {
  std::int32_t y0 = 0;
  std::int32_t y1 = 0;
  std::int32_t x0 = 0;
  std::int32_t x1 = 0;
  std::vector<std::uint8_t> mask;  // (y1 - y0) * (x1 - x0)
};

struct RimVotes {
  std::vector<std::int64_t> support;
  std::vector<std::int64_t> contra;
};

struct RayPropResult {
  std::vector<std::int32_t> bestD;
  std::vector<Vec3i16> bestK;
  std::vector<std::int32_t> bestAlong;
  std::vector<std::uint8_t> found;
};

struct RectI {
  std::int32_t y0 = 0;
  std::int32_t y1 = 0;
  std::int32_t x0 = 0;
  std::int32_t x1 = 0;
};

// Pixel reader callback used by demand-driven lazy span floods (returns pixel at global x, y).
using PixelReader = std::function<Rgba8(std::int32_t x, std::int32_t y)>;
using StopCheck = std::function<bool()>;

[[nodiscard]] std::vector<std::uint8_t> computeFlatMask(const ImageView& img,
                                                        std::uint8_t minAlpha = 1);

[[nodiscard]] std::vector<std::uint8_t> computeWideFlatMask(
    const ImageView& img, std::int32_t coreR = kFlatCoreRadius,
    std::int32_t dilateR = kFlatDilateRadius, std::optional<Rgb8> skipRgb = std::nullopt);

[[nodiscard]] std::vector<std::uint8_t> dilateBool(std::span<const std::uint8_t> mask,
                                                   std::int32_t width, std::int32_t height,
                                                   std::int32_t radius);

[[nodiscard]] Rgba8 resolveSeedPx(const ImageView& img, std::int32_t sx, std::int32_t sy,
                                  SmartFillMode mode, std::span<const Rgb8> knownInks);

[[nodiscard]] std::vector<Rgb8> dedupKnownInks(std::span<const Rgb8> knownInks);

[[nodiscard]] std::vector<Vec3d> inkVectorsFromSeed(Rgba8 seedPx, std::span<const Rgb8> inks);

[[nodiscard]] RimVotes rimVoteKnownInksTile(const ImageView& img, Rgba8 seedPx, SmartFillMode mode,
                                            std::span<const Rgb8> knownInks,
                                            std::span<const std::uint8_t> coreMask = {});

[[nodiscard]] std::vector<Rgb8> filterValidatedInks(std::span<const Rgb8> knownInks,
                                                    const RimVotes& votes);

// Demand-driven 4-connected span flood of exact `seedPx` pixels returning its mask & bbox,
// or std::nullopt if the seed pixel does not match `seedPx` or `shouldStop()` triggers.
[[nodiscard]] std::optional<RimMaskResult> spanFloodSeedMatch(
    std::int32_t width, std::int32_t height, std::int32_t sx, std::int32_t sy, Rgba8 seedPx,
    bool opaqueOnly, const PixelReader& readPixel, const StopCheck& shouldStop = {});

// Compute localized rim-validation mask strictly around I (radius kRimVoteRadius = 8 px).
[[nodiscard]] RimMaskResult computeRimMaskAndBbox(std::int32_t width, std::int32_t height,
                                                  std::int32_t sx, std::int32_t sy, Rgba8 seedPx,
                                                  SmartFillMode mode, const PixelReader& readPixel,
                                                  const StopCheck& shouldStop = {});

[[nodiscard]] std::optional<TwoEndmemberSolution> twoEndmembersSolve(
    Vec3d d, std::span<const EndmemberCand> cands, bool allowZeroShare);

[[nodiscard]] RayPropResult rayProp3x3(std::span<const Vec3i16> diffI,
                                       std::span<const std::int32_t> dist2I,
                                       std::span<const std::uint8_t> workActive, std::int32_t width,
                                       std::int32_t height, std::int32_t passes,
                                       std::span<const std::uint8_t> excludeMask = {});

// Unified Stage 1 unmix (Paths A-D). Never reads RGB bytes where alpha == 0.
[[nodiscard]] UnmixResult unmixTile(const ImageView& img, Rgba8 seedPx, SmartFillMode mode,
                                    std::span<const Rgb8> knownInks = {},
                                    std::span<const std::uint8_t> activeMask = {},
                                    bool inksPrevalidated = false,
                                    std::span<const std::uint8_t> rimMask = {},
                                    std::int32_t tolerance = 0);

[[nodiscard]] constexpr std::uint32_t packRgb(Rgb8 c) noexcept {
  return (static_cast<std::uint32_t>(c.r) << 16U) | (static_cast<std::uint32_t>(c.g) << 8U) |
         static_cast<std::uint32_t>(c.b);
}

[[nodiscard]] constexpr Rgb8 unpackRgb(std::uint32_t packed) noexcept {
  return Rgb8{.r = static_cast<std::uint8_t>((packed >> 16U) & 0xFFU),
              .g = static_cast<std::uint8_t>((packed >> 8U) & 0xFFU),
              .b = static_cast<std::uint8_t>(packed & 0xFFU)};
}

[[nodiscard]] constexpr double dist2Rgb(Rgb8 a, Rgb8 b) noexcept {
  const double dr = static_cast<double>(a.r) - static_cast<double>(b.r);
  const double dg = static_cast<double>(a.g) - static_cast<double>(b.g);
  const double db = static_cast<double>(a.b) - static_cast<double>(b.b);
  return (dr * dr) + (dg * dg) + (db * db);
}

void dedupSortedU32(std::vector<std::uint32_t>& vals);

// Internal opaque-tile state shared between Path C (smart_unmix_opaque.cpp) and Path D
// (smart_unmix_pathd.cpp).
struct OpaqueBase {
  std::int32_t w = 0;
  std::int32_t h = 0;
  std::size_t n = 0;
  std::vector<Vec3i16> diffI;
  std::vector<std::int32_t> dist2I;
  std::vector<std::uint8_t> wideFlat;
  std::vector<std::uint8_t> active;
  bool anyActive = false;
  bool anyNonZero = false;
  bool anyTransparent = false;
};

[[nodiscard]] constexpr std::int32_t toleranceReach(std::int32_t tolerance) noexcept {
  return ((tolerance * 255) + 500) / 1000;
}

[[nodiscard]] inline bool withinReach(Vec3i16 d, std::int32_t reach) noexcept {
  const auto absDiff = [](std::int16_t v) noexcept -> std::int32_t {
    const auto iv = static_cast<std::int32_t>(v);
    return iv < 0 ? -iv : iv;
  };
  return absDiff(d.x) <= reach && absDiff(d.y) <= reach && absDiff(d.z) <= reach;
}

[[nodiscard]] std::vector<std::int16_t> separableBoxCount(std::span<const std::uint8_t> mask,
                                                          std::int32_t w, std::int32_t h,
                                                          std::int32_t radius);

// Internal Path C & Path D entry points implemented in smart_unmix_opaque.cpp &
// smart_unmix_pathd.cpp.
[[nodiscard]] UnmixResult unmixPathD(const ImageView& img, Rgba8 seedPx, const OpaqueBase& b,
                                     std::span<const std::uint8_t> activeMask,
                                     std::int32_t tolerance);

[[nodiscard]] UnmixResult unmixOpaqueTile(const ImageView& img, Rgba8 seedPx,
                                          std::span<const Rgb8> candInks,
                                          std::span<const std::uint8_t> activeMask,
                                          std::int32_t tolerance);

}  // namespace sf::fill::smart
