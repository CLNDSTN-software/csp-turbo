#pragma once

// Zero-libm deterministic maths, Spec constants, pixel helpers, and closed-form solvers for
// Smart Fill v6 (docs/design/colour-and-fill.md, "Painting it").

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#if defined(_MSC_VER) || defined(__SSE4_1__) || defined(__AVX2__)
#include <immintrin.h>
#endif

#include "sf/compositor/pixels.hpp"
#include "sf/model/tiles.hpp"

namespace sf::fill::smart {

// Architectural bounds registered in tools/checks/limits.json:
inline constexpr std::size_t kMaxKnownInks = 8;     // Session recent-ink hint cap.
inline constexpr std::int32_t kMaxRun = 18;         // Bounded cross-section length (px).
inline constexpr std::int32_t kMaxPinchSteps = 16;  // Bounded simple-path 1-bit pinch length.
inline constexpr std::int32_t kMaxLocalRays = 12;   // Noise cap on quantized local rays (Path D).
inline constexpr double kMaxFitPx = 12.0;           // Chebyshev pixel-radius cap on before/after.
inline constexpr double kMostReach = 22.0;          // Corner/tip carry reach (splice cap = 23.0).
inline constexpr std::size_t kMaxCachedInputTiles = 32;   // LRU cap on retained raw input tiles.
inline constexpr std::size_t kMaxCachedUnmixTiles = 16;   // LRU cap on retained Stage 1 unmix tiles.

// Halo and algorithmic parameters (algebraically tied to kTileSize = 256):
inline constexpr std::int32_t kInkWindow = 4;
inline constexpr std::int32_t kRimVoteRadius = 8;
inline constexpr std::int32_t kFlatCoreRadius = 3;
inline constexpr std::int32_t kFlatDilateRadius = 7;
inline constexpr std::int32_t kStage1OpaqueHalo = 14;  // >= max(3+7+4=14, 3*4=12).
inline constexpr std::int32_t kCovHalo = 76;           // 23 + 12 + 22.5 + 18 = 75.5 < 76 << 256.
inline constexpr std::int32_t kBoxMargin = kCovHalo + kMaxPinchSteps + 2;  // 94 px.

inline constexpr double kLineSlack = 2.0;
inline constexpr double kLineSlack2 = 4.0;
inline constexpr double kStrong = 24.0;
inline constexpr double kStrong2 = 576.0;
inline constexpr double kShareBound = 1.5;
inline constexpr double kGramSin2Floor = 0.05;
inline constexpr double kPerpMin2 = 256.0;
inline constexpr std::int32_t kRimMinSupport = 3;
inline constexpr std::int32_t kRimContraBound = 3;
inline constexpr std::int32_t kValJumpBound = 64;
inline constexpr std::int32_t kShallowValBound = 135;
inline constexpr std::int8_t kFloodTiePrio = 2;  // O wins equal (level, wave) ties.
inline constexpr std::int64_t kInfMass = std::int64_t{1} << 30;
inline constexpr double kBendGate = 0.25;
inline constexpr double kJoined = 1.5;
inline constexpr double kJoined2 = 2.25;
inline constexpr std::size_t kFitPoints = 16;
inline constexpr std::size_t kCurvedFitMin = 8;
inline constexpr std::int32_t kMadRadius = 5;
inline constexpr double kEdgeTol = 0.1;
inline constexpr double kStrengthSlopeLo = 0.0;
inline constexpr double kStrengthSlopeHi = 0.5;
inline constexpr double kStrengthWindow = 0.35;
inline constexpr std::size_t kStrengthSamples = 24;
inline constexpr double kStrengthSlack = 0.02;

inline constexpr int kPolyQ = 28;
inline constexpr std::int64_t kPolyScale = std::int64_t{1} << kPolyQ;
inline constexpr double kPolyInv = 1.0 / static_cast<double>(kPolyScale);
inline constexpr std::size_t kSinLutSize = 1024;
inline constexpr double kPi = 3.14159265358979323846;

struct Rgb8 {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  constexpr bool operator==(const Rgb8&) const noexcept = default;
};

struct Rgba8 {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  std::uint8_t a = 0;
  constexpr bool operator==(const Rgba8&) const noexcept = default;
};

struct Point2d {
  double x = 0.0;
  double y = 0.0;
  constexpr bool operator==(const Point2d&) const noexcept = default;
};

struct Vec3d {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  constexpr bool operator==(const Vec3d&) const noexcept = default;
};

struct Vec3i16 {
  std::int16_t x = 0;
  std::int16_t y = 0;
  std::int16_t z = 0;
  constexpr bool operator==(const Vec3i16&) const noexcept = default;
};

// Straight RGBA8 image buffer in row-major order.
struct ImageRgba8 {
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::vector<Rgba8> pixels;

  [[nodiscard]] const Rgba8& at(std::int32_t x, std::int32_t y) const noexcept {
    return pixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
                  static_cast<std::size_t>(x)];
  }
  [[nodiscard]] Rgba8& at(std::int32_t x, std::int32_t y) noexcept {
    return pixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
                  static_cast<std::size_t>(x)];
  }
};

// Non-owning view into a row-major straight RGBA8 image with arbitrary row stride.
struct ImageView {
  const Rgba8* data = nullptr;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::int32_t stride = 0;

  [[nodiscard]] const Rgba8& at(std::int32_t x, std::int32_t y) const noexcept {
    return data[(static_cast<std::size_t>(y) * static_cast<std::size_t>(stride)) +
                static_cast<std::size_t>(x)];
  }
};

[[nodiscard]] inline ImageView viewOf(const ImageRgba8& image) noexcept {
  return ImageView{.data = image.pixels.data(),
                   .width = image.width,
                   .height = image.height,
                   .stride = image.width};
}

[[nodiscard]] inline ImageView subView(const ImageView& view, std::int32_t x0, std::int32_t y0,
                                       std::int32_t w, std::int32_t h) noexcept {
  return ImageView{.data = view.data +
                           (static_cast<std::size_t>(y0) * static_cast<std::size_t>(view.stride)) +
                           static_cast<std::size_t>(x0),
                   .width = w,
                   .height = h,
                   .stride = view.stride};
}

// Literal 1024-entry Q15 LUT for sin(2 * pi * i / 1024) (2 KiB, zero runtime libm sin).
inline constexpr std::array<std::int16_t, kSinLutSize> kSin2PiQ15 = {
    0,      201,    402,    603,    804,    1005,   1206,   1407,   1608,   1809,   2009,   2210,
    2410,   2611,   2811,   3012,   3212,   3412,   3612,   3811,   4011,   4210,   4410,   4609,
    4808,   5007,   5205,   5404,   5602,   5800,   5998,   6195,   6393,   6590,   6786,   6983,
    7179,   7375,   7571,   7767,   7962,   8157,   8351,   8545,   8739,   8933,   9126,   9319,
    9512,   9704,   9896,   10087,  10278,  10469,  10659,  10849,  11039,  11228,  11417,  11605,
    11793,  11980,  12167,  12353,  12539,  12725,  12910,  13094,  13279,  13462,  13645,  13828,
    14010,  14191,  14372,  14553,  14732,  14912,  15090,  15269,  15446,  15623,  15800,  15976,
    16151,  16325,  16499,  16673,  16846,  17018,  17189,  17360,  17530,  17700,  17869,  18037,
    18204,  18371,  18537,  18703,  18868,  19032,  19195,  19357,  19519,  19680,  19841,  20000,
    20159,  20317,  20475,  20631,  20787,  20942,  21096,  21250,  21403,  21554,  21705,  21856,
    22005,  22154,  22301,  22448,  22594,  22739,  22884,  23027,  23170,  23311,  23452,  23592,
    23731,  23870,  24007,  24143,  24279,  24413,  24547,  24680,  24811,  24942,  25072,  25201,
    25329,  25456,  25582,  25708,  25832,  25955,  26077,  26198,  26319,  26438,  26556,  26674,
    26790,  26905,  27019,  27133,  27245,  27356,  27466,  27575,  27683,  27790,  27896,  28001,
    28105,  28208,  28310,  28411,  28510,  28609,  28706,  28803,  28898,  28992,  29085,  29177,
    29268,  29358,  29447,  29534,  29621,  29706,  29791,  29874,  29956,  30037,  30117,  30195,
    30273,  30349,  30424,  30498,  30571,  30643,  30714,  30783,  30852,  30919,  30985,  31050,
    31113,  31176,  31237,  31297,  31356,  31414,  31470,  31526,  31580,  31633,  31685,  31736,
    31785,  31833,  31880,  31926,  31971,  32014,  32057,  32098,  32137,  32176,  32213,  32250,
    32285,  32318,  32351,  32382,  32412,  32441,  32469,  32495,  32521,  32545,  32567,  32589,
    32609,  32628,  32646,  32663,  32678,  32692,  32705,  32717,  32728,  32737,  32745,  32752,
    32757,  32761,  32765,  32766,  32767,  32766,  32765,  32761,  32757,  32752,  32745,  32737,
    32728,  32717,  32705,  32692,  32678,  32663,  32646,  32628,  32609,  32589,  32567,  32545,
    32521,  32495,  32469,  32441,  32412,  32382,  32351,  32318,  32285,  32250,  32213,  32176,
    32137,  32098,  32057,  32014,  31971,  31926,  31880,  31833,  31785,  31736,  31685,  31633,
    31580,  31526,  31470,  31414,  31356,  31297,  31237,  31176,  31113,  31050,  30985,  30919,
    30852,  30783,  30714,  30643,  30571,  30498,  30424,  30349,  30273,  30195,  30117,  30037,
    29956,  29874,  29791,  29706,  29621,  29534,  29447,  29358,  29268,  29177,  29085,  28992,
    28898,  28803,  28706,  28609,  28510,  28411,  28310,  28208,  28105,  28001,  27896,  27790,
    27683,  27575,  27466,  27356,  27245,  27133,  27019,  26905,  26790,  26674,  26556,  26438,
    26319,  26198,  26077,  25955,  25832,  25708,  25582,  25456,  25329,  25201,  25072,  24942,
    24811,  24680,  24547,  24413,  24279,  24143,  24007,  23870,  23731,  23592,  23452,  23311,
    23170,  23027,  22884,  22739,  22594,  22448,  22301,  22154,  22005,  21856,  21705,  21554,
    21403,  21250,  21096,  20942,  20787,  20631,  20475,  20317,  20159,  20000,  19841,  19680,
    19519,  19357,  19195,  19032,  18868,  18703,  18537,  18371,  18204,  18037,  17869,  17700,
    17530,  17360,  17189,  17018,  16846,  16673,  16499,  16325,  16151,  15976,  15800,  15623,
    15446,  15269,  15090,  14912,  14732,  14553,  14372,  14191,  14010,  13828,  13645,  13462,
    13279,  13094,  12910,  12725,  12539,  12353,  12167,  11980,  11793,  11605,  11417,  11228,
    11039,  10849,  10659,  10469,  10278,  10087,  9896,   9704,   9512,   9319,   9126,   8933,
    8739,   8545,   8351,   8157,   7962,   7767,   7571,   7375,   7179,   6983,   6786,   6590,
    6393,   6195,   5998,   5800,   5602,   5404,   5205,   5007,   4808,   4609,   4410,   4210,
    4011,   3811,   3612,   3412,   3212,   3012,   2811,   2611,   2410,   2210,   2009,   1809,
    1608,   1407,   1206,   1005,   804,    603,    402,    201,    0,      -201,   -402,   -603,
    -804,   -1005,  -1206,  -1407,  -1608,  -1809,  -2009,  -2210,  -2410,  -2611,  -2811,  -3012,
    -3212,  -3412,  -3612,  -3811,  -4011,  -4210,  -4410,  -4609,  -4808,  -5007,  -5205,  -5404,
    -5602,  -5800,  -5998,  -6195,  -6393,  -6590,  -6786,  -6983,  -7179,  -7375,  -7571,  -7767,
    -7962,  -8157,  -8351,  -8545,  -8739,  -8933,  -9126,  -9319,  -9512,  -9704,  -9896,  -10087,
    -10278, -10469, -10659, -10849, -11039, -11228, -11417, -11605, -11793, -11980, -12167, -12353,
    -12539, -12725, -12910, -13094, -13279, -13462, -13645, -13828, -14010, -14191, -14372, -14553,
    -14732, -14912, -15090, -15269, -15446, -15623, -15800, -15976, -16151, -16325, -16499, -16673,
    -16846, -17018, -17189, -17360, -17530, -17700, -17869, -18037, -18204, -18371, -18537, -18703,
    -18868, -19032, -19195, -19357, -19519, -19680, -19841, -20000, -20159, -20317, -20475, -20631,
    -20787, -20942, -21096, -21250, -21403, -21554, -21705, -21856, -22005, -22154, -22301, -22448,
    -22594, -22739, -22884, -23027, -23170, -23311, -23452, -23592, -23731, -23870, -24007, -24143,
    -24279, -24413, -24547, -24680, -24811, -24942, -25072, -25201, -25329, -25456, -25582, -25708,
    -25832, -25955, -26077, -26198, -26319, -26438, -26556, -26674, -26790, -26905, -27019, -27133,
    -27245, -27356, -27466, -27575, -27683, -27790, -27896, -28001, -28105, -28208, -28310, -28411,
    -28510, -28609, -28706, -28803, -28898, -28992, -29085, -29177, -29268, -29358, -29447, -29534,
    -29621, -29706, -29791, -29874, -29956, -30037, -30117, -30195, -30273, -30349, -30424, -30498,
    -30571, -30643, -30714, -30783, -30852, -30919, -30985, -31050, -31113, -31176, -31237, -31297,
    -31356, -31414, -31470, -31526, -31580, -31633, -31685, -31736, -31785, -31833, -31880, -31926,
    -31971, -32014, -32057, -32098, -32137, -32176, -32213, -32250, -32285, -32318, -32351, -32382,
    -32412, -32441, -32469, -32495, -32521, -32545, -32567, -32589, -32609, -32628, -32646, -32663,
    -32678, -32692, -32705, -32717, -32728, -32737, -32745, -32752, -32757, -32761, -32765, -32766,
    -32767, -32766, -32765, -32761, -32757, -32752, -32745, -32737, -32728, -32717, -32705, -32692,
    -32678, -32663, -32646, -32628, -32609, -32589, -32567, -32545, -32521, -32495, -32469, -32441,
    -32412, -32382, -32351, -32318, -32285, -32250, -32213, -32176, -32137, -32098, -32057, -32014,
    -31971, -31926, -31880, -31833, -31785, -31736, -31685, -31633, -31580, -31526, -31470, -31414,
    -31356, -31297, -31237, -31176, -31113, -31050, -30985, -30919, -30852, -30783, -30714, -30643,
    -30571, -30498, -30424, -30349, -30273, -30195, -30117, -30037, -29956, -29874, -29791, -29706,
    -29621, -29534, -29447, -29358, -29268, -29177, -29085, -28992, -28898, -28803, -28706, -28609,
    -28510, -28411, -28310, -28208, -28105, -28001, -27896, -27790, -27683, -27575, -27466, -27356,
    -27245, -27133, -27019, -26905, -26790, -26674, -26556, -26438, -26319, -26198, -26077, -25955,
    -25832, -25708, -25582, -25456, -25329, -25201, -25072, -24942, -24811, -24680, -24547, -24413,
    -24279, -24143, -24007, -23870, -23731, -23592, -23452, -23311, -23170, -23027, -22884, -22739,
    -22594, -22448, -22301, -22154, -22005, -21856, -21705, -21554, -21403, -21250, -21096, -20942,
    -20787, -20631, -20475, -20317, -20159, -20000, -19841, -19680, -19519, -19357, -19195, -19032,
    -18868, -18703, -18537, -18371, -18204, -18037, -17869, -17700, -17530, -17360, -17189, -17018,
    -16846, -16673, -16499, -16325, -16151, -15976, -15800, -15623, -15446, -15269, -15090, -14912,
    -14732, -14553, -14372, -14191, -14010, -13828, -13645, -13462, -13279, -13094, -12910, -12725,
    -12539, -12353, -12167, -11980, -11793, -11605, -11417, -11228, -11039, -10849, -10659, -10469,
    -10278, -10087, -9896,  -9704,  -9512,  -9319,  -9126,  -8933,  -8739,  -8545,  -8351,  -8157,
    -7962,  -7767,  -7571,  -7375,  -7179,  -6983,  -6786,  -6590,  -6393,  -6195,  -5998,  -5800,
    -5602,  -5404,  -5205,  -5007,  -4808,  -4609,  -4410,  -4210,  -4011,  -3811,  -3612,  -3412,
    -3212,  -3012,  -2811,  -2611,  -2410,  -2210,  -2009,  -1809,  -1608,  -1407,  -1206,  -1005,
    -804,   -603,   -402,   -201,
};

[[nodiscard]] inline double sin2PiLut(double x) noexcept {
  if (!std::isfinite(x)) {
    return 0.0;
  }
  const double frac = x - std::floor(x);
  const auto idx =
      static_cast<std::size_t>(std::floor((frac * static_cast<double>(kSinLutSize)) + 0.5)) &
      (kSinLutSize - 1U);
  return static_cast<double>(kSin2PiQ15[idx]) * (1.0 / 32767.0);
}

[[nodiscard]] inline double sincLut(double m) noexcept {
  const double am = std::abs(m);
  if (am < 1e-6) {
    return 1.0;
  }
  return sin2PiLut(0.5 * am) / (kPi * am);
}

[[nodiscard]] inline std::uint64_t isqrt64(std::uint64_t n) noexcept {
  if (n == 0) {
    return 0;
  }
  std::uint64_t x = std::uint64_t{1} << ((64 - std::countl_zero(n) + 1) >> 1);
  while (true) {
    const std::uint64_t y = (x + (n / x)) >> 1;
    if (y >= x) {
      return x;
    }
    x = y;
  }
}

[[nodiscard]] inline double fsqrt(double x) noexcept {
  const auto bits = std::bit_cast<std::uint64_t>(x);
  const std::uint64_t expBits = (bits >> 52) & 0x7FFULL;
  const bool sign = (bits >> 63) != 0;
  if (sign || expBits == 0x7FFULL || bits == 0) {
    return 0.0;
  }
  int exp = 0;
  double m = std::frexp(x, &exp);
  if ((exp & 1) != 0) {
    m *= 2.0;
    exp -= 1;
  }
  const auto scaled = static_cast<std::uint64_t>(m * 1125899906842624.0);
  const std::uint64_t r = isqrt64(scaled);
  return std::ldexp(static_cast<double>(r), (exp >> 1) - 25);
}

// IEEE-754 round-half-to-even (matches Python round() and np.rint()).
[[nodiscard]] inline std::int64_t roundEven(double x) noexcept {
#if defined(_MSC_VER) || defined(__SSE4_1__) || defined(__AVX2__)
  const __m128d v = _mm_set_sd(x);
  const __m128d r = _mm_round_sd(_mm_setzero_pd(), v, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
  return _mm_cvttsd_si64(r);
#else
  return static_cast<std::int64_t>(std::nearbyint(x));
#endif
}

[[nodiscard]] inline std::uint8_t clampByte(std::int64_t v) noexcept {
  if (v <= 0) {
    return 0;
  }
  if (v >= 255) {
    return 255;
  }
  return static_cast<std::uint8_t>(v);
}

[[nodiscard]] inline double clampDouble(double v, double lo, double hi) noexcept {
  return std::clamp(v, lo, hi);
}

[[nodiscard]] inline double dist2(Point2d a, Point2d b) noexcept {
  const double dx = b.x - a.x;
  const double dy = b.y - a.y;
  return (dx * dx) + (dy * dy);
}

[[nodiscard]] inline double dist(Point2d a, Point2d b) noexcept {
  return fsqrt(dist2(a, b));
}

[[nodiscard]] inline std::optional<std::pair<double, double>> solve2x2(double a11, double a12,
                                                                       double a22, double b1,
                                                                       double b2) noexcept {
  const double det = (a11 * a22) - (a12 * a12);
  if (std::abs(det) < 1e-12) {
    return std::nullopt;
  }
  const double inv = 1.0 / det;
  return std::pair<double, double>{((a22 * b1) - (a12 * b2)) * inv,
                                   ((a11 * b2) - (a12 * b1)) * inv};
}

[[nodiscard]] inline std::optional<Vec3d> solve3x3Sym(double s00, double s01, double s02,
                                                      double s11, double s12, double s22, double b0,
                                                      double b1, double b2) noexcept {
  const double c00 = (s11 * s22) - (s12 * s12);
  const double c01 = -((s01 * s22) - (s12 * s02));
  const double c02 = (s01 * s12) - (s11 * s02);
  const double det = (s00 * c00) + (s01 * c01) + (s02 * c02);
  if (std::abs(det) < 1e-12) {
    return std::nullopt;
  }
  const double c11 = (s00 * s22) - (s02 * s02);
  const double c12 = -((s00 * s12) - (s01 * s02));
  const double c22 = (s00 * s11) - (s01 * s01);
  const double inv = 1.0 / det;
  return Vec3d{.x = ((c00 * b0) + (c01 * b1) + (c02 * b2)) * inv,
               .y = ((c01 * b0) + (c11 * b1) + (c12 * b2)) * inv,
               .z = ((c02 * b0) + (c12 * b1) + (c22 * b2)) * inv};
}

[[nodiscard]] inline std::optional<std::pair<double, double>> fitPoly1(
    std::span<const double> ts, std::span<const double> ys) noexcept {
  if (ts.size() < 2 || ts.size() != ys.size()) {
    return std::nullopt;
  }
  double st = 0.0;
  double sy = 0.0;
  double st2 = 0.0;
  double sty = 0.0;
  for (std::size_t i = 0; i < ts.size(); ++i) {
    const double t = ts[i];
    const double y = ys[i];
    st += t;
    sy += y;
    st2 += t * t;
    sty += t * y;
  }
  return solve2x2(static_cast<double>(ts.size()), st, st2, sy, sty);
}

[[nodiscard]] inline std::optional<Vec3d> fitPoly2(std::span<const double> ts,
                                                   std::span<const double> ys) noexcept {
  if (ts.size() < 3 || ts.size() != ys.size()) {
    return std::nullopt;
  }
  double s1 = 0.0;
  double s2 = 0.0;
  double s3 = 0.0;
  double s4 = 0.0;
  double sy = 0.0;
  double sty = 0.0;
  double st2y = 0.0;
  for (std::size_t i = 0; i < ts.size(); ++i) {
    const double t = ts[i];
    const double t2 = t * t;
    const double y = ys[i];
    s1 += t;
    s2 += t2;
    s3 += t2 * t;
    s4 += t2 * t2;
    sy += y;
    sty += t * y;
    st2y += t2 * y;
  }
  return solve3x3Sym(static_cast<double>(ts.size()), s1, s2, s2, s3, s4, sy, sty, st2y);
}

[[nodiscard]] inline double medianInPlace(std::span<double> vals) {
  if (vals.empty()) {
    return 0.0;
  }
  std::sort(vals.begin(), vals.end());
  const std::size_t mid = vals.size() >> 1;
  if ((vals.size() & 1U) != 0U) {
    return vals[mid];
  }
  return 0.5 * (vals[mid - 1] + vals[mid]);
}

[[nodiscard]] inline double medianInPlace(std::vector<double>& vals) {
  return medianInPlace(std::span<double>(vals));
}

[[nodiscard]] inline Pixel straightToPm8(Rgba8 p) noexcept {
  return premultiplied(StraightPixel(p.r, p.g, p.b, p.a));
}

[[nodiscard]] inline Rgba8 pm8ToStraight(const Pixel& pm) noexcept {
  const StraightPixel s = straight(pm);
  return Rgba8{.r = static_cast<std::uint8_t>(s[0]),
               .g = static_cast<std::uint8_t>(s[1]),
               .b = static_cast<std::uint8_t>(s[2]),
               .a = static_cast<std::uint8_t>(s[kAlpha])};
}

}  // namespace sf::fill::smart
