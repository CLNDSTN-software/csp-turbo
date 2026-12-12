#pragma once

// Stage 2 of Smart Fill v6: D4-symmetric 1D valley detector with F1 perpendicular saddle
// rejection, O(N) region flood, monotonic fringe snap, gap-closing square-core dam, wave-sync
// 256-bucket ordered flood, and zero-overhead optional (bfsDist, parentDir, waveLevel) trace.

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "sf/foundation/jobs.hpp"

namespace sf::fill::smart {

// Cardinal parent direction from which this pixel was first reached during Stage 2 wave flood.
enum class FloodParentDir : std::uint8_t {
  None = 0,   // Seed or unreached pixel.
  Up = 1,     // Parent is (y - 1, x).
  Down = 2,   // Parent is (y + 1, x).
  Left = 3,   // Parent is (y, x - 1).
  Right = 4,  // Parent is (y, x + 1).
};

struct CardinalBackDir {
  std::int32_t dy = 0;
  std::int32_t dx = 0;
  FloodParentDir dir = FloodParentDir::None;
  FloodParentDir backDir = FloodParentDir::None;
};

inline constexpr std::array<CardinalBackDir, 4> kCardinalBackDirs = {
    {{-1, 0, FloodParentDir::Up, FloodParentDir::Down},
     {1, 0, FloodParentDir::Down, FloodParentDir::Up},
     {0, -1, FloodParentDir::Left, FloodParentDir::Right},
     {0, 1, FloodParentDir::Right, FloodParentDir::Left}}};

// Optional Stage 2 diagnostic trace for future leak / close-off / let-through visualizers.
// Allocated ONLY when caller passes non-null `SmartFillTrace*` (nullptr in all M1 fills).
struct SmartFillTrace {
  static constexpr std::uint32_t kUnreached = std::numeric_limits<std::uint32_t>::max();

  std::int32_t originX = 0;
  std::int32_t originY = 0;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::vector<std::uint32_t> bfsDist;
  std::vector<std::uint8_t> parentDir;
  std::vector<std::uint8_t> waveLevel;
  std::vector<std::uint8_t> h8;

  // Optional deferred trace mode (0 ms click-to-paint overhead when deferBfs == true).
  bool deferBfs = false;
  bool hasDeferred = false;
  std::int32_t deferredSeedX = 0;
  std::int32_t deferredSeedY = 0;
  std::int32_t deferredGap = 0;
  std::vector<std::int8_t> deferredLab0;
  std::vector<std::uint8_t> deferredBgO;
};

// Completes bfsDist/parentDir/waveLevel for a trace produced with deferBfs == true.
void finishDeferredTrace(SmartFillTrace& trace);

[[nodiscard]] inline std::int32_t paddedH8(std::span<const std::uint8_t> h8, std::int32_t w,
                                           std::int32_t h, std::int32_t x, std::int32_t y,
                                           std::int32_t padVal) noexcept {
  if (x < 0 || x >= w || y < 0 || y >= h) {
    return padVal;
  }
  return static_cast<std::int32_t>(h8[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w)) +
                                      static_cast<std::size_t>(x)]);
}

[[nodiscard]] std::vector<std::uint8_t> spanFloodMask(std::span<const std::uint8_t> mask,
                                                      std::int32_t w, std::int32_t h,
                                                      std::int32_t sx, std::int32_t sy);

// Stage 2 region flood step predicate (zero/vm cardinal & diagonal rules, shared by gap=0 & gap>=1).
[[nodiscard]] bool canStepRegionPixel(std::span<const std::uint8_t> h8,
                                      std::span<const std::uint8_t> vm, std::int32_t w,
                                      std::int32_t h, bool hasAa, bool hasVm, std::int32_t x,
                                      std::int32_t y, std::int32_t dx, std::int32_t dy) noexcept;

// Bounded, D4-symmetric, tile-invariant (reach <= kBoxMargin = 94 px) two-tier rescue of isolated
// trapped h8==0 pockets inside soft/textured brush fringes and dry-grain pores before remaining
// unreached h8==0 pixels are stamped lab=2 (O). Also resumes Stage 2 zero/vm region flooding from
// any newly rescued specks (respecting outsideZone).
void rescueTrappedZeroSpecks(std::vector<std::int8_t>& lab, std::span<const std::uint8_t> h8,
                             std::span<const std::uint8_t> vm, std::span<const std::uint8_t> bgO,
                             std::span<const std::uint8_t> outsideZone, std::int32_t w,
                             std::int32_t h, bool hasAa);

void recordInteriorTrace(SmartFillTrace& trace, std::span<const std::int8_t> lab,
                         std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                         std::int32_t sx, std::int32_t sy);

[[nodiscard]] std::optional<std::vector<std::int8_t>> computeGapClosedRegions(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
    std::span<const std::uint8_t> bgO, std::int32_t w, std::int32_t h, std::int32_t sx,
    std::int32_t sy, std::int32_t gap, SmartFillTrace* trace);

[[nodiscard]] std::vector<std::int8_t> computeMicroPitFallback(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
    std::span<const std::uint8_t> vm, std::span<const std::uint8_t> bgO, std::int32_t w,
    std::int32_t h, std::int32_t sx, std::int32_t sy, bool hasAa, SmartFillTrace* trace);

[[nodiscard]] std::vector<std::uint8_t> computeValleyMask(std::span<const std::uint8_t> h8,
                                                          std::int32_t width, std::int32_t height);

[[nodiscard]] std::optional<std::pair<std::int32_t, std::int32_t>> snapMonotonicFringe(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
    std::span<const std::uint8_t> vm, std::int32_t width, std::int32_t height, std::int32_t sy,
    std::int32_t sx) noexcept;

[[nodiscard]] std::vector<std::int8_t> computeRegions(
    std::span<const std::uint8_t> h8, std::int32_t width, std::int32_t height, std::int32_t sx,
    std::int32_t sy, std::span<const std::uint8_t> bgO = {}, std::int32_t gap = 0,
    SmartFillTrace* trace = nullptr, const JobContext* job = nullptr);

struct OpenUIResult {
  std::vector<std::uint8_t> uI;
  std::vector<std::pair<std::int32_t, std::int32_t>> pixels;
};

// Discover U_I: open pixels ((h8 < 255) & (lab0 == 0)) 4-reachable from lab0 == 1.
[[nodiscard]] std::vector<std::uint8_t> discoverOpenUI(std::span<const std::uint8_t> h8,
                                                       std::span<const std::int8_t> lab0,
                                                       std::int32_t width, std::int32_t height,
                                                       const JobContext* job = nullptr);

[[nodiscard]] OpenUIResult discoverOpenUIWithList(std::span<const std::uint8_t> h8,
                                                  std::span<const std::int8_t> lab0,
                                                  std::int32_t width, std::int32_t height,
                                                  const JobContext* job = nullptr);

// Order-independent wave-synchronous 256-bucket Meyer watershed over U_I.
// When `trace != nullptr`, records monotone bfsDist, parentDir, and waveLevel without altering
// any output label (guaranteed bit-identical to `trace == nullptr`).
[[nodiscard]] std::vector<std::int8_t> orderedFlood(std::span<const std::uint8_t> h8,
                                                    std::span<const std::int8_t> lab0,
                                                    std::int32_t width, std::int32_t height,
                                                    SmartFillTrace* trace = nullptr,
                                                    const JobContext* job = nullptr);

[[nodiscard]] std::vector<std::int8_t> orderedFloodWithUI(
    std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
    std::span<const std::uint8_t> uI,
    std::span<const std::pair<std::int32_t, std::int32_t>> uIList, std::int32_t width,
    std::int32_t height, SmartFillTrace* trace = nullptr, const JobContext* job = nullptr);

void clearGapRegionsScratchPool() noexcept;

}  // namespace sf::fill::smart
