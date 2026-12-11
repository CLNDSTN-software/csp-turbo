#include "smart_sections.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#if defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__))
#include <immintrin.h>
#endif

#include "smart_math.hpp"

namespace sf::fill::smart {
namespace {

inline constexpr std::uint16_t kInfMass16 = 0xFFFFU;

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

bool enteredValleyDrop(std::int32_t peak1, std::int32_t v) noexcept {
  return peak1 >= 48 && v <= (peak1 * 40) / 100 && (peak1 - v) >= 40;
}

bool exitedValleyRise(std::int32_t valMin, std::int32_t v) noexcept {
  return v >= std::max((valMin * 5) / 2, valMin + 40);
}

struct ValleyScanState {
  std::int32_t peak1 = 0;
  std::int32_t valMin = 256;
  std::int32_t valPos = -1;
  bool inValley = false;
};

bool stepValleyScan(ValleyScanState& st, std::int32_t t, std::int32_t v) noexcept {
  if (st.inValley) {
    if (v < st.valMin) {
      st.valMin = v;
      st.valPos = t;
      return false;
    }
    return exitedValleyRise(st.valMin, v);
  }
  if (v > st.peak1) {
    st.peak1 = v;
  } else if (enteredValleyDrop(st.peak1, v)) {
    st.inValley = true;
    st.valMin = v;
    st.valPos = t;
  }
  return false;
}

std::optional<std::int32_t> findValleySplit(std::span<const std::uint8_t> vals,
                                            bool fromHi) noexcept {
  const auto n = static_cast<std::int32_t>(vals.size());
  if (n < 4) {
    return std::nullopt;
  }
  ValleyScanState st;
  for (std::int32_t t = 0; t < n; ++t) {
    const std::int32_t idx = fromHi ? (n - 1 - t) : t;
    if (stepValleyScan(st, t, vals[static_cast<std::size_t>(idx)])) {
      return fromHi ? (n - 1 - st.valPos) : st.valPos;
    }
  }
  return std::nullopt;
}

bool enteredWallDrop(std::int32_t peak1, std::int32_t v) noexcept {
  return peak1 >= 64 && v <= (peak1 * 70) / 100 && (peak1 - v) >= 40;
}

void updateWallDropState(ValleyScanState& st, std::int32_t i, std::int32_t v) noexcept {
  if (st.inValley) {
    if (v < st.valMin) {
      st.valMin = v;
      st.valPos = i;
    }
    return;
  }
  if (v > st.peak1) {
    st.peak1 = v;
  } else if (enteredWallDrop(st.peak1, v)) {
    st.inValley = true;
    st.valMin = v;
    st.valPos = i;
  }
}

std::optional<std::pair<std::int32_t, std::int32_t>> findWallDivider(
    std::span<const std::uint8_t> colH8, std::int32_t lo, std::int32_t hi, bool fromHi) noexcept {
  const std::int32_t step = fromHi ? -1 : 1;
  std::int32_t i = fromHi ? hi : lo;
  ValleyScanState st;
  std::int32_t postValleyPeak = 0;
  bool droppedAfterRise = false;
  const std::int32_t startPos = fromHi ? hi : lo;
  for (std::int32_t steps = 0; i >= lo && i <= hi && steps < kMaxRun; i += step, ++steps) {
    const std::int32_t v = colH8[static_cast<std::size_t>(i)];
    if (v == 255) {
      // A true thin divider next to a solid h8==255 wall is at most <= 5 px wide from the
      // open boundary to its valley floor, and reaches h8==255 within <= 2 AA pixels of the
      // valley without traversing another interior textured stroke plateau.
      if (st.inValley && st.valPos != -1 && !droppedAfterRise &&
          std::abs(st.valPos - startPos) <= 4 &&
          std::abs(i - st.valPos) <= 2) {
        return std::pair<std::int32_t, std::int32_t>{st.valPos, i};
      }
      return std::nullopt;
    }
    const bool wasInValley = st.inValley;
    const std::int32_t prevValPos = st.valPos;
    updateWallDropState(st, i, v);
    if (st.inValley) {
      if (!wasInValley || st.valPos != prevValPos) {
        postValleyPeak = v;
        droppedAfterRise = false;
      } else if (v > postValleyPeak) {
        postValleyPeak = v;
      } else if (v + 16 < postValleyPeak) {
        droppedAfterRise = true;
      }
    }
  }
  return std::nullopt;
}

struct FlankSpec {
  std::int32_t first;
  std::int32_t step;
  bool atEdge;
};

void markSingleFlank(const std::uint8_t* lineH8, std::int32_t lo, std::int32_t hi, FlankSpec f,
                     std::uint8_t* lineSure) noexcept {
  if (f.atEdge) {
    return;
  }
  std::int32_t i = f.first;
  std::int32_t last = -1;
  std::int32_t steps = 0;
  while (i >= lo && i <= hi && steps < kMaxRun) {
    const std::int32_t hv = lineH8[static_cast<std::size_t>(i)];
    if (hv <= last || hv >= 255) {
      break;
    }
    last = hv;
    i += f.step;
    ++steps;
  }
  if (i < lo || i > hi || lineH8[static_cast<std::size_t>(i)] != 255) {
    return;
  }
  if (steps == 0) {
    lineSure[static_cast<std::size_t>(f.first)] = 1;
    return;
  }
  const std::int32_t a = std::min(f.first, i - f.step);
  const std::int32_t b = std::max(f.first, i - f.step);
  for (std::int32_t r = a; r <= b; ++r) {
    lineSure[static_cast<std::size_t>(r)] = 1;
  }
}

void markSureFlanks(const std::uint8_t* lineH8, std::int32_t lineLen, std::int32_t lo,
                    std::int32_t hi, std::uint8_t* lineSure) noexcept {
  markSingleFlank(lineH8, lo, hi, FlankSpec{lo, 1, lo == 0}, lineSure);
  markSingleFlank(lineH8, lo, hi, FlankSpec{hi, -1, hi == lineLen - 1}, lineSure);
}

std::int64_t sumColRange(const std::uint8_t* lineH8, std::int32_t lo, std::int32_t hi) noexcept {
  std::int64_t smass = 0;
  for (std::int32_t k = lo; k <= hi; ++k) {
    smass += lineH8[static_cast<std::size_t>(k)];
  }
  return smass;
}

void fillMassRange(std::uint16_t* lineMass, std::int32_t lo, std::int32_t hi,
                   std::uint16_t mass) noexcept {
  for (std::int32_t k = lo; k <= hi; ++k) {
    lineMass[static_cast<std::size_t>(k)] = mass;
  }
}

Section makeMomentSection(const std::uint8_t* lineH8, std::int32_t j, std::int32_t subLo,
                          std::int32_t subHi, std::int8_t side, bool row,
                          std::optional<std::pair<std::int32_t, std::int32_t>> oCut) noexcept {
  std::int64_t smass = 0;
  double num = 0.0;
  for (std::int32_t k = subLo; k <= subHi; ++k) {
    const std::int64_t v = lineH8[static_cast<std::size_t>(k)];
    smass += v;
    num += static_cast<double>(v) * static_cast<double>(k - subLo);
  }
  const double invMass = (smass > 0) ? (1.0 / static_cast<double>(smass)) : 0.0;
  const double relC = num * invMass;
  double varNum = 0.0;
  for (std::int32_t k = subLo; k <= subHi; ++k) {
    const double d = static_cast<double>(k - subLo) - relC;
    varNum += static_cast<double>(lineH8[static_cast<std::size_t>(k)]) * d * d;
  }
  Section s;
  s.line = j;
  s.lo = subLo;
  s.hi = subHi;
  s.mass = smass;
  s.centre = static_cast<double>(subLo) + relC;
  s.rawCentre = s.centre;
  s.var = varNum * invMass;
  s.supp = subHi - subLo + 1;
  s.side = side;
  s.row = row;
  if (oCut.has_value()) {
    s.hasOCut = true;
    s.oCutLo = oCut->first;
    s.oCutHi = oCut->second;
  }
  return s;
}

bool tryEmitWallDividerSide(const std::uint8_t* lineH8, std::int32_t lineLen, std::int32_t j,
                            std::int32_t lo, std::int32_t hi, bool fromHi, bool row,
                            std::uint16_t* lineMass, std::vector<Section>& lineSecs) {
  const auto wd = findWallDivider(
      std::span<const std::uint8_t>(lineH8, static_cast<std::size_t>(lineLen)), lo, hi, fromHi);
  if (!wd.has_value()) {
    return false;
  }
  const std::int32_t valPos = wd->first;
  const std::int32_t wallPos = wd->second;
  const std::int32_t subLo = fromHi ? valPos : lo;
  const std::int32_t subHi = fromHi ? hi : valPos;
  if (subHi - subLo + 1 > kMaxRun) {
    return false;
  }
  const std::int64_t smass = sumColRange(lineH8, subLo, subHi);
  if (smass <= 0) {
    return false;
  }
  fillMassRange(lineMass, subLo, subHi, static_cast<std::uint16_t>(smass));
  std::optional<std::pair<std::int32_t, std::int32_t>> oCut;
  if (!fromHi && valPos <= wallPos) {
    oCut = {valPos, wallPos};
  } else if (fromHi && wallPos <= valPos) {
    oCut = {wallPos, valPos};
  }
  lineSecs.push_back(makeMomentSection(lineH8, j, subLo, subHi, fromHi ? 1 : -1, row, oCut));
  return true;
}

bool emitWallDividerIfAny(const std::uint8_t* lineH8, std::int32_t lineLen, std::int32_t j,
                          std::int32_t lo, std::int32_t hi, std::int8_t above, std::int8_t below,
                          bool row, std::uint16_t* lineMass, std::vector<Section>& lineSecs) {
  const std::int32_t runLen = hi - lo + 1;
  const bool checkDiv = (above == 1 && below != 2) || (below == 1 && above != 2) ||
                        (runLen > kMaxRun && (above == 1 || below == 1));
  if (!checkDiv) {
    return false;
  }
  bool emitted = false;
  if (above == 1 &&
      tryEmitWallDividerSide(lineH8, lineLen, j, lo, hi, false, row, lineMass, lineSecs)) {
    emitted = true;
  }
  if (below == 1 &&
      tryEmitWallDividerSide(lineH8, lineLen, j, lo, hi, true, row, lineMass, lineSecs)) {
    emitted = true;
  }
  return emitted;
}

bool isStrictEdgePeak(const std::uint8_t* lineH8, std::int32_t lo, std::int32_t hi,
                      std::int32_t edgePos, std::int32_t v0, std::int32_t v1) noexcept {
  if (v0 <= 0 || v0 >= 255 || v0 <= v1) {
    return false;
  }
  for (std::int32_t k = lo; k <= hi; ++k) {
    if (k != edgePos && lineH8[static_cast<std::size_t>(k)] >= v0) {
      return false;
    }
  }
  return true;
}

bool hasParallelEdgeNeighbor(std::span<const std::uint8_t> gridH8, std::int32_t numLines,
                             std::int32_t lineLen, std::int32_t j, std::int32_t edgePos,
                             std::int32_t v0) noexcept {
  const std::int32_t tol = std::max(6, v0 / 12);
  const bool leftPar =
      j > 0 && std::abs(v0 - static_cast<std::int32_t>(gridH8[idx2d(edgePos, j - 1, lineLen)])) <=
                   tol;
  const bool rightPar =
      j + 1 < numLines &&
      std::abs(v0 - static_cast<std::int32_t>(gridH8[idx2d(edgePos, j + 1, lineLen)])) <= tol;
  return leftPar || rightPar;
}

void tryEmitMirroredBorder(std::span<const std::uint8_t> gridH8, const std::uint8_t* lineH8,
                           std::int32_t numLines, std::int32_t lineLen, std::int32_t j,
                           std::int32_t lo, std::int32_t hi, bool atLo, bool atHi,
                           std::int8_t above, std::int8_t below, bool row, std::uint16_t* lineMass,
                           std::vector<Section>& lineSecs) {
  const std::int32_t len = hi - lo + 1;
  const bool topCase = len >= 2 && lo == 0 && hi < lineLen - 1 && atLo && below == 1;
  const bool botCase = len >= 2 && hi == lineLen - 1 && lo > 0 && atHi && above == 1;
  if (!topCase && !botCase) {
    return;
  }
  const std::int32_t edgePos = topCase ? 0 : (lineLen - 1);
  const std::int32_t v0 = lineH8[static_cast<std::size_t>(edgePos)];
  const std::int32_t v1 = lineH8[static_cast<std::size_t>(topCase ? 1 : (lineLen - 2))];
  if (!isStrictEdgePeak(lineH8, lo, hi, edgePos, v0, v1) ||
      !hasParallelEdgeNeighbor(gridH8, numLines, lineLen, j, edgePos, v0)) {
    return;
  }
  std::int64_t tailSum = 0;
  double mVarNum = 0.0;
  for (std::int32_t d = 1; d < len; ++d) {
    const std::int32_t k = topCase ? d : (lineLen - 1 - d);
    const std::int64_t tv = lineH8[static_cast<std::size_t>(k)];
    tailSum += tv;
    mVarNum += 2.0 * static_cast<double>(d * d) * static_cast<double>(tv);
  }
  const std::int64_t mMass = v0 + (2 * tailSum);
  if (mMass <= 0) {
    return;
  }
  fillMassRange(lineMass, lo, hi, static_cast<std::uint16_t>(mMass));
  Section s;
  s.line = j;
  s.lo = lo;
  s.hi = hi;
  s.mass = mMass;
  s.centre = static_cast<double>(edgePos);
  s.rawCentre = s.centre;
  s.var = mVarNum / static_cast<double>(mMass);
  s.supp = (2 * len) - 1;
  s.side = topCase ? 1 : -1;
  s.row = row;
  s.mirrored = true;
  lineSecs.push_back(s);
}

struct RunExtractCtx {
  std::span<const std::uint8_t> h8;
  std::span<const std::int8_t> lab0;
  std::int32_t numLines = 0;
  std::int32_t lineLen = 0;
  bool row = false;
  bool atLoCanvas = false;
  bool atHiCanvas = false;
};

void appendLineSections(std::vector<Section>& pool, std::span<const Section> lineSecs) {
  for (const Section& s : lineSecs) {
    pool.push_back(s);
  }
}

void applyInteriorTailShift(const std::uint8_t* lineH8, const std::int8_t* lineLab0,
                            std::int32_t lineLen, std::int32_t subLo, std::int32_t subHi,
                            std::int8_t sideS, Section& s) noexcept {
  const std::int32_t iIdx = sideS > 0 ? (subHi + 1) : (subLo - 1);
  if (iIdx < 0 || iIdx >= lineLen || lineLab0[static_cast<std::size_t>(iIdx)] != 1 ||
      lineH8[static_cast<std::size_t>(iIdx)] == 0) {
    return;
  }
  const std::int32_t iNext = iIdx + sideS;
  const bool nextIsI =
      iNext >= 0 && iNext < lineLen && lineLab0[static_cast<std::size_t>(iNext)] == 1;
  const double vTail =
      (nextIsI ? 1.0 : 0.5) * static_cast<double>(lineH8[static_cast<std::size_t>(iIdx)]);
  const double relC = s.centre - static_cast<double>(subLo);
  const double relI = static_cast<double>(iIdx - subLo);
  const double massD = static_cast<double>(s.mass);
  const double totalW = massD + vTail;
  const double newRelC = ((relC * massD) + (relI * vTail)) / totalW;
  const double d0 = relC - newRelC;
  const double d1 = relI - newRelC;
  s.var = ((massD * (s.var + (d0 * d0))) + (vTail * d1 * d1)) / totalW;
  s.supp += 1;
  s.tailWeight = vTail;
  s.tailK = iIdx - subLo;
  s.centre = static_cast<double>(subLo) + newRelC;
  s.rawCentre = s.centre;
}

void processBridgeRun(const std::uint8_t* lineH8, const std::int8_t* lineLab0,
                      const RunExtractCtx& ctx, std::int32_t j, std::int32_t lo, std::int32_t hi,
                      std::int8_t below, std::uint16_t* lineMass, std::vector<Section>& pool) {
  const bool fromHi = below == 1;
  std::int32_t subLo = lo;
  std::int32_t subHi = hi;
  std::optional<std::pair<std::int32_t, std::int32_t>> oCut;
  const std::span<const std::uint8_t> vals(lineH8 + lo, static_cast<std::size_t>(hi - lo + 1));
  if (const auto vOff = findValleySplit(vals, fromHi)) {
    const std::int32_t vIdx = lo + *vOff;
    if (fromHi) {
      subLo = vIdx;
      if (lo <= vIdx - 1) {
        oCut = {lo, vIdx - 1};
      }
    } else {
      subHi = vIdx;
      if (vIdx + 1 <= hi) {
        oCut = {vIdx + 1, hi};
      }
    }
    const std::int64_t smass = sumColRange(lineH8, subLo, subHi);
    if (smass == 0) {
      return;
    }
    fillMassRange(lineMass, subLo, subHi, static_cast<std::uint16_t>(smass));
  }
  const std::int8_t sideS = below == 1 ? 1 : -1;
  Section s = makeMomentSection(lineH8, j, subLo, subHi, sideS, ctx.row, oCut);
  if (!oCut.has_value()) {
    applyInteriorTailShift(lineH8, lineLab0, ctx.lineLen, subLo, subHi, sideS, s);
  }
  pool.push_back(s);
}

void fillUnsetMassWithInf(std::uint16_t* lineMass, std::int32_t lo, std::int32_t hi) noexcept {
  for (std::int32_t k = lo; k <= hi; ++k) {
    if (lineMass[static_cast<std::size_t>(k)] == 0) {
      lineMass[static_cast<std::size_t>(k)] = kInfMass16;
    }
  }
}

void processRunSegment(const std::uint8_t* lineH8, const std::int8_t* lineLab0,
                       const RunExtractCtx& ctx, std::int32_t j, std::int32_t lo, std::int32_t hi,
                       std::vector<Section>& lineSecs, std::uint16_t* lineMass,
                       std::uint8_t* lineSure, std::vector<Section>& pool) {
  markSureFlanks(lineH8, ctx.lineLen, lo, hi, lineSure);
  const std::int8_t above = lo > 0 ? lineLab0[static_cast<std::size_t>(lo - 1)] : std::int8_t{0};
  const std::int8_t below =
      hi + 1 < ctx.lineLen ? lineLab0[static_cast<std::size_t>(hi + 1)] : std::int8_t{0};

  lineSecs.clear();
  const bool emittedDiv = emitWallDividerIfAny(lineH8, ctx.lineLen, j, lo, hi, above, below,
                                               ctx.row, lineMass, lineSecs);
  if (hi - lo + 1 > kMaxRun || emittedDiv) {
    fillUnsetMassWithInf(lineMass, lo, hi);
    appendLineSections(pool, lineSecs);
    return;
  }

  const std::int64_t mass = sumColRange(lineH8, lo, hi);
  fillMassRange(lineMass, lo, hi, static_cast<std::uint16_t>(mass));
  if (mass == 0) {
    return;
  }
  if (lo == 0 || hi == ctx.lineLen - 1) {
    tryEmitMirroredBorder(ctx.h8, lineH8, ctx.numLines, ctx.lineLen, j, lo, hi, ctx.atLoCanvas,
                          ctx.atHiCanvas, above, below, ctx.row, lineMass, lineSecs);
    appendLineSections(pool, lineSecs);
    return;
  }
  if ((above == 1 && below == 2) || (above == 2 && below == 1)) {
    processBridgeRun(lineH8, lineLab0, ctx, j, lo, hi, below, lineMass, pool);
  }
}

void extractRunsRowMajor(const RunExtractCtx& ctx, std::vector<Section>& pool,
                         std::vector<Section>& lineSecs, std::vector<std::int32_t>& lineOff,
                         std::vector<std::uint16_t>& massOf, std::vector<std::uint8_t>& sure) {
  const std::size_t n =
      static_cast<std::size_t>(ctx.numLines) * static_cast<std::size_t>(ctx.lineLen);
  lineOff.resize(static_cast<std::size_t>(ctx.numLines) + 1);
  massOf.assign(n, 0);
  sure.assign(n, 0);

  const std::int32_t len = ctx.lineLen;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
#endif
  for (std::int32_t j = 0; j < ctx.numLines; ++j) {
    lineOff[static_cast<std::size_t>(j)] = static_cast<std::int32_t>(pool.size());
    const std::size_t rowBase =
        static_cast<std::size_t>(j) * static_cast<std::size_t>(ctx.lineLen);
    const std::uint8_t* lineH8 = ctx.h8.data() + rowBase;
    const std::int8_t* lineLab0 = ctx.lab0.data() + rowBase;
    std::uint16_t* lineMass = massOf.data() + rowBase;
    std::uint8_t* lineSure = sure.data() + rowBase;

    std::int32_t r = 0;
    while (r < len) {
#if defined(__AVX2__)
      while (r + 32 <= len) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lineLab0 + r));
        const std::uint32_t m =
            static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vZero)));
        if (m == 0U) {
          r += 32;
        } else {
          r += static_cast<std::int32_t>(std::countr_zero(m));
          break;
        }
      }
#endif
      while (r < len && lineLab0[r] != 0) {
        ++r;
      }
      if (r >= len) {
        break;
      }
      const std::int32_t lo = r;
      while (r < len && lineLab0[r] == 0) {
        ++r;
      }
      processRunSegment(lineH8, lineLab0, ctx, j, lo, r - 1, lineSecs, lineMass, lineSure, pool);
    }
  }
  lineOff[static_cast<std::size_t>(ctx.numLines)] = static_cast<std::int32_t>(pool.size());
}

void transposeGridBlocked(std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
                          std::int32_t width, std::int32_t height, std::vector<std::uint8_t>& h8T,
                          std::vector<std::int8_t>& lab0T) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  h8T.resize(n);
  lab0T.resize(n);
  const std::uint8_t* srcH = h8.data();
  const std::int8_t* srcL = lab0.data();
  std::uint8_t* dstH = h8T.data();
  std::int8_t* dstL = lab0T.data();
  constexpr std::int32_t kBlk = 16;
  for (std::int32_t y0 = 0; y0 < height; y0 += kBlk) {
    const std::int32_t y1 = std::min(y0 + kBlk, height);
    for (std::int32_t x0 = 0; x0 < width; x0 += kBlk) {
      const std::int32_t x1 = std::min(x0 + kBlk, width);
      for (std::int32_t y = y0; y < y1; ++y) {
        const std::size_t sRow = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
        for (std::int32_t x = x0; x < x1; ++x) {
          const std::size_t dst =
              (static_cast<std::size_t>(x) * static_cast<std::size_t>(height)) +
              static_cast<std::size_t>(y);
          dstH[dst] = srcH[sRow + static_cast<std::size_t>(x)];
          dstL[dst] = srcL[sRow + static_cast<std::size_t>(x)];
        }
      }
    }
  }
}

void computeFreeMaskInPlace(std::span<const std::int8_t> lab0,
                            std::span<const std::uint8_t> colSure,
                            std::span<const std::uint8_t> rowSure, std::int32_t width,
                            std::int32_t height, std::vector<std::uint8_t>& freeMask) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  freeMask.assign(n, 0);
  const std::int8_t* lPtr = lab0.data();
  const std::uint8_t* cPtr = colSure.data();
  const std::uint8_t* rPtr = rowSure.data();
  std::uint8_t* fPtr = freeMask.data();
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
#endif
  for (std::int32_t y = 0; y < height; ++y) {
    const std::size_t rowBase = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    std::int32_t x = 0;
#if defined(__AVX2__)
    for (; x + 32 <= width; x += 32) {
      const __m256i vL =
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lPtr + rowBase + x));
      const __m256i vR =
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rPtr + rowBase + x));
      const __m256i vOk =
          _mm256_and_si256(_mm256_cmpeq_epi8(vL, vZero), _mm256_cmpeq_epi8(vR, vZero));
      std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vOk));
      while (m != 0U) {
        const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
        const std::int32_t cx = x + bit;
        if (cPtr[(static_cast<std::size_t>(cx) * static_cast<std::size_t>(height)) +
                 static_cast<std::size_t>(y)] == 0) {
          fPtr[rowBase + static_cast<std::size_t>(cx)] = 1;
        }
        m &= m - 1U;
      }
    }
#endif
    for (; x < width; ++x) {
      const std::size_t i = rowBase + static_cast<std::size_t>(x);
      if (lPtr[i] == 0 && rPtr[i] == 0 &&
          cPtr[(static_cast<std::size_t>(x) * static_cast<std::size_t>(height)) +
               static_cast<std::size_t>(y)] == 0) {
        fPtr[i] = 1;
      }
    }
  }
}

void markOkSections(std::vector<Section>& pool, std::span<const std::uint16_t> colMass,
                    std::span<const std::uint16_t> rowMass, std::int32_t width,
                    std::int32_t height) noexcept {
  for (Section& s : pool) {
    const std::int32_t at =
        std::clamp(static_cast<std::int32_t>(std::floor(s.centre + 0.5)), s.lo, s.hi);
    if (!s.row) {
      s.ok = colMass[idx2d(at, s.line, height)] <= rowMass[idx2d(s.line, at, width)];
    } else {
      s.ok = rowMass[idx2d(at, s.line, width)] <= colMass[idx2d(s.line, at, height)];
    }
  }
}

}  // namespace

void buildSmoothedSectionsInPlace(std::span<const std::uint8_t> h8,
                                  std::span<const std::int8_t> lab0, std::int32_t width,
                                  std::int32_t height, CanvasEdges edges, Stage3Scratch& scratch) {
  transposeGridBlocked(h8, lab0, width, height, scratch.h8T, scratch.lab0T);

  scratch.pool.clear();
  extractRunsRowMajor(RunExtractCtx{.h8 = scratch.h8T,
                                    .lab0 = scratch.lab0T,
                                    .numLines = width,
                                    .lineLen = height,
                                    .row = false,
                                    .atLoCanvas = edges.top,
                                    .atHiCanvas = edges.bottom},
                      scratch.pool, scratch.lineSecs, scratch.colLineOff, scratch.colMass,
                      scratch.colSure);
  extractRunsRowMajor(RunExtractCtx{.h8 = h8,
                                    .lab0 = lab0,
                                    .numLines = height,
                                    .lineLen = width,
                                    .row = true,
                                    .atLoCanvas = edges.left,
                                    .atHiCanvas = edges.right},
                      scratch.pool, scratch.lineSecs, scratch.rowLineOff, scratch.rowMass,
                      scratch.rowSure);

  computeFreeMaskInPlace(lab0, scratch.colSure, scratch.rowSure, width, height, scratch.free);
  markOkSections(scratch.pool, scratch.colMass, scratch.rowMass, width, height);
  linkAndSmoothSectionsCsr(scratch.pool, scratch.colLineOff, scratch.rowLineOff, h8, width,
                           scratch.okSecs);
}

ExtractedSections buildSmoothedSections(std::span<const std::uint8_t> h8,
                                        std::span<const std::int8_t> lab0, std::int32_t width,
                                        std::int32_t height, CanvasEdges edges) {
  Stage3Scratch scratch;
  buildSmoothedSectionsInPlace(h8, lab0, width, height, edges, scratch);
  ExtractedSections out;
  out.okSecs = std::move(scratch.okSecs);
  out.free = std::move(scratch.free);
  return out;
}

}  // namespace sf::fill::smart
