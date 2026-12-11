#include "smart_composite.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "smart_math.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

Rgba8 blendBelowTargetPx(Rgba8 t, double cv, double stA, double stPmR, double stPmG, double stPmB,
                         double fR, double fG, double fB) noexcept {
  const double tA = static_cast<double>(t.a) / 255.0;
  const double tPmR = tA > 0.0 ? ((static_cast<double>(t.r) / 255.0) * tA) : 0.0;
  const double tPmG = tA > 0.0 ? ((static_cast<double>(t.g) / 255.0) * tA) : 0.0;
  const double tPmB = tA > 0.0 ? ((static_cast<double>(t.b) / 255.0) * tA) : 0.0;
  double nPmR = 0.0;
  double nPmG = 0.0;
  double nPmB = 0.0;
  double nPmA = 0.0;
  if (stA == 0.0) {
    const double wAdd = std::min(1.0 - tA, cv);
    nPmR = tPmR + (wAdd * fR);
    nPmG = tPmG + (wAdd * fG);
    nPmB = tPmB + (wAdd * fB);
    nPmA = tA + wAdd;
  } else {
    nPmR = tPmR + (cv * (fR - stPmR));
    nPmG = tPmG + (cv * (fG - stPmG));
    nPmB = tPmB + (cv * (fB - stPmB));
    nPmA = tA + (cv * (1.0 - stA));
  }
  nPmR = clampDouble(nPmR, 0.0, 1.0);
  nPmG = clampDouble(nPmG, 0.0, 1.0);
  nPmB = clampDouble(nPmB, 0.0, 1.0);
  nPmA = clampDouble(nPmA, 0.0, 1.0);
  const std::uint8_t outA = clampByte(roundEven(nPmA * 255.0));
  if (outA == 0) {
    return Rgba8{0, 0, 0, 0};
  }
  const double invA = nPmA > 1e-9 ? (1.0 / nPmA) : 0.0;
  return Rgba8{.r = clampByte(roundEven(nPmR * invA * 255.0)),
               .g = clampByte(roundEven(nPmG * invA * 255.0)),
               .b = clampByte(roundEven(nPmB * invA * 255.0)),
               .a = outA};
}

ImageRgba8 compositeBelowEmpty(std::span<const double> cov, std::int32_t width, std::int32_t height,
                               const CompositeParams& params) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  ImageRgba8 out{width, height, std::vector<Rgba8>(n, Rgba8{0, 0, 0, 0})};
  for (std::size_t i = 0; i < n; ++i) {
    const double cv = clampDouble(cov[i] * params.opacity, 0.0, 1.0);
    const std::uint8_t a = clampByte(roundEven(cv * 255.0));
    if (a > 0) {
      out.pixels[i] =
          Rgba8{.r = params.fillColor.r, .g = params.fillColor.g, .b = params.fillColor.b, .a = a};
    }
  }
  return out;
}

ImageRgba8 compositeBelow(const ImageView& targetImg, std::span<const double> cov,
                          std::int32_t width, std::int32_t height, const CompositeParams& params) {
  if (targetImg.data == nullptr) {
    return compositeBelowEmpty(cov, width, height, params);
  }
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  ImageRgba8 out{width, height, std::vector<Rgba8>(n, Rgba8{0, 0, 0, 0})};
  const double stA = static_cast<double>(params.targetSeedPx.a) / 255.0;
  const double stPmR = (static_cast<double>(params.targetSeedPx.r) / 255.0) * stA;
  const double stPmG = (static_cast<double>(params.targetSeedPx.g) / 255.0) * stA;
  const double stPmB = (static_cast<double>(params.targetSeedPx.b) / 255.0) * stA;
  const double fR = static_cast<double>(params.fillColor.r) / 255.0;
  const double fG = static_cast<double>(params.fillColor.g) / 255.0;
  const double fB = static_cast<double>(params.fillColor.b) / 255.0;
  for (std::int32_t y = 0; y < height; ++y) {
    for (std::int32_t x = 0; x < width; ++x) {
      const std::size_t i = idx2d(x, y, width);
      const Rgba8 t = targetImg.at(x, y);
      const double cv = clampDouble(cov[i] * params.opacity, 0.0, 1.0);
      out.pixels[i] = cv <= 0.0 ? (t.a == 0 ? Rgba8{0, 0, 0, 0} : t)
                                : blendBelowTargetPx(t, cv, stA, stPmR, stPmG, stPmB, fR, fG, fB);
    }
  }
  return out;
}

ImageRgba8 compositeEraseLayer(const ImageView& srcImg, std::span<const double> wF,
                               std::span<const double> aInkF, std::span<const double> cov,
                               const CompositeParams& params) {
  ImageRgba8 out;
  out.width = srcImg.width;
  out.height = srcImg.height;
  out.pixels.resize(static_cast<std::size_t>(srcImg.width) *
                    static_cast<std::size_t>(srcImg.height));
  for (std::int32_t y = 0; y < srcImg.height; ++y) {
    for (std::int32_t x = 0; x < srcImg.width; ++x) {
      const std::size_t i = idx2d(x, y, srcImg.width);
      const Rgba8 p = srcImg.at(x, y);
      const double wRep =
          params.mode == SmartFillMode::Below
              ? clampDouble(cov[i] * params.opacity, 0.0, 1.0)
              : clampDouble(std::min(wF[i], (1.0 - aInkF[i]) * cov[i]) * params.opacity, 0.0, 1.0);
      if (p.a == 0) {
        out.pixels[i] = Rgba8{0, 0, 0, 0};
        continue;
      }
      if (wRep <= 0.0) {
        out.pixels[i] = p;
        continue;
      }
      const std::uint8_t newA = clampByte(roundEven(static_cast<double>(p.a) * (1.0 - wRep)));
      out.pixels[i] =
          newA == 0 ? Rgba8{0, 0, 0, 0} : Rgba8{.r = p.r, .g = p.g, .b = p.b, .a = newA};
    }
  }
  return out;
}

Rgba8 compositeSameTransRefillPx(Rgba8 p, double wRep, Rgba8 seedPx, Rgb8 fillColor) noexcept {
  if (p.a == 0) {
    return Rgba8{0, 0, 0, 0};
  }
  const double ia = static_cast<double>(p.a) * (1.0 / 255.0);
  if (seedPx.a == 255) {
    const double frac = clampDouble(wRep / ia, 0.0, 1.0);
    const double nr = static_cast<double>(p.r) +
                      (frac * (static_cast<double>(fillColor.r) - static_cast<double>(seedPx.r)));
    const double ng = static_cast<double>(p.g) +
                      (frac * (static_cast<double>(fillColor.g) - static_cast<double>(seedPx.g)));
    const double nb = static_cast<double>(p.b) +
                      (frac * (static_cast<double>(fillColor.b) - static_cast<double>(seedPx.b)));
    return Rgba8{.r = clampByte(roundEven(nr)),
                 .g = clampByte(roundEven(ng)),
                 .b = clampByte(roundEven(nb)),
                 .a = p.a};
  }
  const double saF = static_cast<double>(seedPx.a) * (1.0 / 255.0);
  const double sPmR = (static_cast<double>(seedPx.r) * (1.0 / 255.0)) * saF;
  const double sPmG = (static_cast<double>(seedPx.g) * (1.0 / 255.0)) * saF;
  const double sPmB = (static_cast<double>(seedPx.b) * (1.0 / 255.0)) * saF;
  const double fR = static_cast<double>(fillColor.r) * (1.0 / 255.0);
  const double fG = static_cast<double>(fillColor.g) * (1.0 / 255.0);
  const double fB = static_cast<double>(fillColor.b) * (1.0 / 255.0);
  const double tPmR = (static_cast<double>(p.r) * (1.0 / 255.0)) * ia;
  const double tPmG = (static_cast<double>(p.g) * (1.0 / 255.0)) * ia;
  const double tPmB = (static_cast<double>(p.b) * (1.0 / 255.0)) * ia;
  const double outPmR = clampDouble(tPmR + (wRep * (fR - sPmR)), 0.0, 1.0);
  const double outPmG = clampDouble(tPmG + (wRep * (fG - sPmG)), 0.0, 1.0);
  const double outPmB = clampDouble(tPmB + (wRep * (fB - sPmB)), 0.0, 1.0);
  const double outA = clampDouble(ia + (wRep * (1.0 - saF)), 0.0, 1.0);
  const std::uint8_t outAByte = clampByte(roundEven(outA * 255.0));
  if (outAByte == 0) {
    return Rgba8{0, 0, 0, 0};
  }
  const double invA = outA > 1e-9 ? (1.0 / outA) : 0.0;
  return Rgba8{.r = clampByte(roundEven(outPmR * invA * 255.0)),
               .g = clampByte(roundEven(outPmG * invA * 255.0)),
               .b = clampByte(roundEven(outPmB * invA * 255.0)),
               .a = outAByte};
}

Rgba8 compositeSameTransFreshPx(Rgba8 p, double wRep, Rgb8 fillColor) noexcept {
  const std::int64_t behind =
      std::clamp(roundEven(wRep * 65025.0), std::int64_t{0}, std::int64_t{65025});
  if (behind <= 0) {
    return p.a == 0 ? Rgba8{0, 0, 0, 0} : p;
  }
  const std::int64_t la = p.a;
  const std::int64_t topW = la * 255;
  const std::int64_t oaNum = topW + behind;
  const std::int64_t outA = (oaNum + 127) / 255;
  if (outA <= 0) {
    return Rgba8{0, 0, 0, 0};
  }
  const std::int64_t lr = la > 0 ? p.r : 0;
  const std::int64_t lg = la > 0 ? p.g : 0;
  const std::int64_t lb = la > 0 ? p.b : 0;
  const std::int64_t half = oaNum >> 1;
  const std::int64_t r =
      ((lr * topW) + (static_cast<std::int64_t>(fillColor.r) * behind) + half) / oaNum;
  const std::int64_t g =
      ((lg * topW) + (static_cast<std::int64_t>(fillColor.g) * behind) + half) / oaNum;
  const std::int64_t b =
      ((lb * topW) + (static_cast<std::int64_t>(fillColor.b) * behind) + half) / oaNum;
  return Rgba8{.r = clampByte(r), .g = clampByte(g), .b = clampByte(b), .a = clampByte(outA)};
}

Rgba8 compositeSameLayerPx(Rgba8 p, double wRep, std::int64_t dfR, std::int64_t dfG,
                           std::int64_t dfB, const CompositeParams& params) noexcept {
  if (wRep <= 0.0) {
    return p.a == 0 ? Rgba8{0, 0, 0, 0} : p;
  }
  if (params.mode == SmartFillMode::SameOpaque) {
    const std::int64_t wQ16 =
        std::clamp(roundEven(wRep * 65536.0), std::int64_t{0}, std::int64_t{65536});
    const std::int64_t dR = ((wQ16 * dfR) + 32768) >> 16;
    const std::int64_t dG = ((wQ16 * dfG) + 32768) >> 16;
    const std::int64_t dB = ((wQ16 * dfB) + 32768) >> 16;
    return Rgba8{.r = clampByte(static_cast<std::int64_t>(p.r) + dR),
                 .g = clampByte(static_cast<std::int64_t>(p.g) + dG),
                 .b = clampByte(static_cast<std::int64_t>(p.b) + dB),
                 .a = 255};
  }
  if (params.seedPx.a > 0) {
    return compositeSameTransRefillPx(p, wRep, params.seedPx, params.fillColor);
  }
  return compositeSameTransFreshPx(p, wRep, params.fillColor);
}

}  // namespace

ImageRgba8 compositeLayer(const ImageView& inputImg, const ImageView& targetImg,
                          std::span<const double> wF, std::span<const double> aInkF,
                          std::span<const double> cov, const CompositeParams& params) {
  if (params.erase) {
    if (params.mode == SmartFillMode::Below && targetImg.data == nullptr) {
      const std::size_t n =
          static_cast<std::size_t>(inputImg.width) * static_cast<std::size_t>(inputImg.height);
      return ImageRgba8{inputImg.width, inputImg.height, std::vector<Rgba8>(n, Rgba8{0, 0, 0, 0})};
    }
    const ImageView src = params.mode == SmartFillMode::Below ? targetImg : inputImg;
    return compositeEraseLayer(src, wF, aInkF, cov, params);
  }
  if (params.mode == SmartFillMode::Below) {
    return compositeBelow(targetImg, cov, inputImg.width, inputImg.height, params);
  }
  ImageRgba8 out{inputImg.width, inputImg.height,
                 std::vector<Rgba8>(static_cast<std::size_t>(inputImg.width) *
                                    static_cast<std::size_t>(inputImg.height))};
  const std::int64_t dfR = static_cast<std::int64_t>(params.fillColor.r) - params.seedPx.r;
  const std::int64_t dfG = static_cast<std::int64_t>(params.fillColor.g) - params.seedPx.g;
  const std::int64_t dfB = static_cast<std::int64_t>(params.fillColor.b) - params.seedPx.b;
  for (std::int32_t y = 0; y < inputImg.height; ++y) {
    for (std::int32_t x = 0; x < inputImg.width; ++x) {
      const std::size_t i = idx2d(x, y, inputImg.width);
      const double wRep = std::min(wF[i], (1.0 - aInkF[i]) * cov[i]) * params.opacity;
      out.pixels[i] = compositeSameLayerPx(inputImg.at(x, y), wRep, dfR, dfG, dfB, params);
    }
  }
  return out;
}

std::vector<std::uint8_t> computeLockAlphaAmounts(std::span<const double> wF,
                                                  std::span<const double> aInkF,
                                                  std::span<const double> cov, SmartFillMode mode,
                                                  double opacity) {
  std::vector<std::uint8_t> out(cov.size(), 0);
  for (std::size_t i = 0; i < cov.size(); ++i) {
    const double wRep =
        mode == SmartFillMode::Below
            ? clampDouble(cov[i] * opacity, 0.0, 1.0)
            : clampDouble(std::min(wF[i], (1.0 - aInkF[i]) * cov[i]) * opacity, 0.0, 1.0);
    out[i] = clampByte(roundEven(wRep * 255.0));
  }
  return out;
}

std::vector<Pixel> straightImageToPm8(const ImageView& img) {
  std::vector<Pixel> out(static_cast<std::size_t>(img.width) *
                         static_cast<std::size_t>(img.height));
  for (std::int32_t y = 0; y < img.height; ++y) {
    for (std::int32_t x = 0; x < img.width; ++x) {
      out[idx2d(x, y, img.width)] = straightToPm8(img.at(x, y));
    }
  }
  return out;
}

ImageRgba8 pm8PixelsToStraightImage(std::span<const Pixel> pm, std::int32_t width,
                                    std::int32_t height) {
  ImageRgba8 out;
  out.width = width;
  out.height = height;
  out.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
  for (std::size_t i = 0; i < out.pixels.size(); ++i) {
    out.pixels[i] = pm8ToStraight(pm[i]);
  }
  return out;
}

}  // namespace sf::fill::smart
