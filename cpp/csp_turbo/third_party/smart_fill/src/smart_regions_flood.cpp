#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "smart_math.hpp"
#include "smart_regions.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

bool directDrop(std::int32_t v, std::int32_t s1, std::int32_t s2, std::int32_t s3) noexcept {
  const std::int32_t halfV = v >> 1;
  const std::int32_t cap = v + 16;
  if (s1 < v && s1 <= halfV) {
    return true;
  }
  if (s1 <= cap && s2 < v && s2 <= halfV) {
    return true;
  }
  return s1 <= cap && s2 <= cap && s3 < v && s3 <= halfV;
}

bool isValley1Px(std::int32_t c, std::int32_t a1, std::int32_t a2, std::int32_t a3,
                 std::int32_t b1, std::int32_t b2, std::int32_t b3) noexcept {
  const std::int32_t dep = c >= 160 ? 24 : 32;
  const std::int32_t aPeak = (a2 > 0 && a2 >= a1 - 16) ? std::max({a1, a2, a3}) : std::max(a1, a2);
  const std::int32_t bPeak = (b2 > 0 && b2 >= b1 - 16) ? std::max({b1, b2, b3}) : std::max(b1, b2);
  const std::int32_t minPeak = std::min(aPeak, bPeak);
  const std::int32_t maxPeak = std::max(aPeak, bPeak);
  const bool stdWall = minPeak >= std::max(c + dep, 136);
  // Textured/charcoal acute tips can dip one flank peak to 104..135 while the trough is deep
  // (c <= 64, both flanks >= c + 64) and the opposite wall is solid (>= 136).
  const bool texturedTrough = (c <= 64 && minPeak >= c + 64 && minPeak >= 104 && maxPeak >= 136);
  return c < 224 && a1 >= c + 8 && b1 >= c + 8 && (stdWall || texturedTrough);
}

bool isValley2Px(std::int32_t c0, std::int32_t c1, std::int32_t a1, std::int32_t a2,
                 std::int32_t a3, std::int32_t b1, std::int32_t b2, std::int32_t b3) noexcept {
  const std::int32_t hiC = std::max(c0, c1);
  const std::int32_t aPeak = (a2 > 0 && a2 >= a1 - 16) ? std::max({a1, a2, a3}) : std::max(a1, a2);
  const std::int32_t bPeak = (b2 > 0 && b2 >= b1 - 16) ? std::max({b1, b2, b3}) : std::max(b1, b2);
  return hiC < 224 && std::abs(c0 - c1) <= 40 && a1 >= c0 + 20 && b1 >= c1 + 20 &&
         std::min(aPeak, bPeak) >= std::max(hiC + 36, 136);
}

void detectValleysX(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                    std::vector<std::uint8_t>& valMask) noexcept {
  const std::uint8_t* hPtr = h8.data();
  std::uint8_t* vmPtr = valMask.data();
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::uint8_t* row = hPtr + rowOff;
    std::uint8_t* vrow = vmPtr + rowOff;
    std::int32_t x = 2;
    while (x + 2 < w) {
#if defined(__AVX2__)
      if (x + 31 < w) {
        const __m256i v32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x - 1));
        if (_mm256_testz_si256(v32, v32)) {
          x += 29;
          continue;
        }
      }
#endif
      // Fast 8-byte zero skip: if row[x-1..x+6] are all zero, neither 1px nor 2px valley
      // can occur at x..x+4 (both require a1 >= c+8 >= 8 or b1 >= c+8 >= 8).
      if (x + 7 < w) {
        std::uint64_t v8 = 0;
        std::memcpy(&v8, row + x - 1, 8);
        if (v8 == 0) {
          x += 5;
          continue;
        }
      }
      const std::int32_t c = row[x];
      const std::int32_t a1 = row[x - 1];
      const std::int32_t b1 = row[x + 1];
      if (a1 >= c + 8 && b1 >= c + 8 && c < 224) {
        const std::int32_t a3 = (x >= 3) ? row[x - 3] : 0;
        const std::int32_t b3 = (x + 3 < w) ? row[x + 3] : 0;
        if (isValley1Px(c, a1, row[x - 2], a3, b1, row[x + 2], b3)) {
          vrow[x] |= 1u;
        }
      }
      if (x + 3 < w && a1 >= c + 20 && c < 224) {
        const std::int32_t c1 = b1;
        const std::int32_t b1_2 = row[x + 2];
        if (b1_2 >= c1 + 20 && c1 < 224) {
          const std::int32_t a3 = (x >= 3) ? row[x - 3] : 0;
          const std::int32_t b3 = (x + 4 < w) ? row[x + 4] : 0;
          if (isValley2Px(c, c1, a1, row[x - 2], a3, b1_2, row[x + 3], b3)) {
            vrow[x] |= 1u;
            vrow[x + 1] |= 1u;
          }
        }
      }
      ++x;
    }
  }
}

void detectValleysY(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                    std::vector<std::uint8_t>& valMask) noexcept {
  const std::uint8_t* hPtr = h8.data();
  std::uint8_t* vmPtr = valMask.data();
  const std::size_t sw = static_cast<std::size_t>(w);
  for (std::int32_t y = 2; y + 2 < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * sw;
    const std::uint8_t* rm3 = (y >= 3) ? (hPtr + rowOff - 3 * sw) : nullptr;
    const std::uint8_t* rm2 = hPtr + rowOff - 2 * sw;
    const std::uint8_t* rm1 = hPtr + rowOff - sw;
    const std::uint8_t* r0  = hPtr + rowOff;
    const std::uint8_t* rp1 = hPtr + rowOff + sw;
    const std::uint8_t* rp2 = hPtr + rowOff + 2 * sw;
    const std::uint8_t* rp3 = (y + 3 < h) ? (hPtr + rowOff + 3 * sw) : nullptr;
    const std::uint8_t* rp4 = (y + 4 < h) ? (hPtr + rowOff + 4 * sw) : nullptr;
    std::uint8_t* vrow0 = vmPtr + rowOff;
    std::uint8_t* vrow1 = vmPtr + rowOff + sw;
    const bool can2 = (y + 3 < h);

    std::int32_t x = 0;
#if defined(__AVX2__)
    const __m256i vSeven = _mm256_set1_epi8(7);
#endif
    while (x < w) {
#if defined(__AVX2__)
      if (x + 32 <= w) {
        const __m256i v32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rm1 + x));
        const __m256i vGt = _mm256_cmpeq_epi8(_mm256_max_epu8(v32, vSeven), vSeven);
        if (_mm256_movemask_epi8(vGt) == -1) {
          x += 32;
          continue;
        }
      }
#endif
      // Fast 8-byte zero skip: both 1px and 2px Y-valleys require rm1[x] >= 8!
      if (x + 8 <= w) {
        std::uint64_t vm1 = 0;
        std::memcpy(&vm1, rm1 + x, 8);
        if (vm1 == 0) {
          x += 8;
          continue;
        }
      }
      const std::int32_t a1 = rm1[x];
      const std::int32_t c = r0[x];
      if (a1 >= c + 8 && c < 224) {
        const std::int32_t b1 = rp1[x];
        if (b1 >= c + 8) {
          const std::int32_t a3 = rm3 ? rm3[x] : 0;
          const std::int32_t b3 = rp3 ? rp3[x] : 0;
          if (isValley1Px(c, a1, rm2[x], a3, b1, rp2[x], b3)) {
            vrow0[x] |= 2u;
          }
        }
        if (can2 && a1 >= c + 20) {
          const std::int32_t c1 = b1;
          const std::int32_t b1_2 = rp2[x];
          if (b1_2 >= c1 + 20 && c1 < 224) {
            const std::int32_t a3 = rm3 ? rm3[x] : 0;
            const std::int32_t b3 = rp4 ? rp4[x] : 0;
            if (isValley2Px(c, c1, a1, rm2[x], a3, b1_2, rp3[x], b3)) {
              vrow0[x] |= 2u;
              vrow1[x] |= 2u;
            }
          }
        }
      }
      ++x;
    }
  }
}

void rejectPerpendicularSaddles(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                                std::vector<std::uint8_t>& valMask) noexcept {
  const std::uint8_t* hPtr = h8.data();
  std::uint8_t* vmPtr = valMask.data();
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    std::uint8_t* vrow = vmPtr + rowOff;
    std::int32_t x = 0;
    while (x < w) {
#if defined(__AVX2__)
      if (x + 32 <= w) {
        const __m256i v32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(vrow + x));
        if (_mm256_testz_si256(v32, v32)) {
          x += 32;
          continue;
        }
      }
#endif
      if (x + 8 <= w) {
        std::uint64_t m8 = 0;
        std::memcpy(&m8, vrow + x, 8);
        if (m8 == 0) {
          x += 8;
          continue;
        }
      }
      const std::uint8_t m = vrow[x];
      if (m != 0u) {
        const std::int32_t v = hPtr[rowOff + x];
        if (v > 0) {
          std::uint8_t keep = m;
          if ((keep & 2u) != 0u) {
            const bool dropL = directDrop(v, paddedH8(h8, w, h, x - 1, y, 255),
                                          paddedH8(h8, w, h, x - 2, y, 255),
                                          paddedH8(h8, w, h, x - 3, y, 255));
            const bool dropR = directDrop(v, paddedH8(h8, w, h, x + 1, y, 255),
                                          paddedH8(h8, w, h, x + 2, y, 255),
                                          paddedH8(h8, w, h, x + 3, y, 255));
            if (dropL && dropR) {
              keep &= ~std::uint8_t{2u};
            }
          }
          if ((keep & 1u) != 0u) {
            const bool dropU = directDrop(v, paddedH8(h8, w, h, x, y - 1, 255),
                                          paddedH8(h8, w, h, x, y - 2, 255),
                                          paddedH8(h8, w, h, x, y - 3, 255));
            const bool dropD = directDrop(v, paddedH8(h8, w, h, x, y + 1, 255),
                                          paddedH8(h8, w, h, x, y + 2, 255),
                                          paddedH8(h8, w, h, x, y + 3, 255));
            if (dropU && dropD) {
              keep &= ~std::uint8_t{1u};
            }
          }
          vrow[x] = keep != 0u ? 1u : 0u;
        } else {
          vrow[x] = 1u;
        }
      }
      ++x;
    }
  }
}

struct WaveSeedProbe {
  bool t1 = false;
  bool t2 = false;
  std::uint32_t bestDist = SmartFillTrace::kUnreached;
  FloodParentDir bestDir = FloodParentDir::None;
};

template <bool RecordTrace>
WaveSeedProbe probeWaveSeedNeighbors(std::span<const std::int8_t> lab0, std::int32_t w,
                                     std::int32_t h, std::int32_t x, std::int32_t y,
                                     const SmartFillTrace* trace) noexcept {
  WaveSeedProbe p;
  for (const CardinalBackDir& de : kCardinalBackDirs) {
    const std::int32_t ny = y + de.dy;
    const std::int32_t nx = x + de.dx;
    if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, w);
    if (lab0[ni] == 1) {
      p.t1 = true;
      if constexpr (RecordTrace) {
        if (trace->bfsDist[ni] < p.bestDist) {
          p.bestDist = trace->bfsDist[ni];
          p.bestDir = de.dir;
        }
      }
    } else if (lab0[ni] == 2) {
      p.t2 = true;
    }
  }
  return p;
}

template <bool RecordTrace>
void seedWavePixel(std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
                   std::int32_t w, std::int32_t h, std::int32_t x, std::int32_t y,
                   std::vector<std::int8_t>& out,
                   std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256>& buckets,
                   SmartFillTrace* trace) {
  const WaveSeedProbe p = probeWaveSeedNeighbors<RecordTrace>(lab0, w, h, x, y, trace);
  if (!p.t1 && !p.t2) {
    return;
  }
  const std::size_t i = idx2d(x, y, w);
  const auto lbl = static_cast<std::int8_t>((p.t1 && p.t2) ? kFloodTiePrio : (p.t1 ? 1 : 2));
  out[i] = lbl;
  buckets[h8[i]].emplace_back(y, x);
  if constexpr (RecordTrace) {
    if (lbl == 1 && p.bestDist != SmartFillTrace::kUnreached) {
      trace->bfsDist[i] = p.bestDist + 1;
      trace->parentDir[i] = static_cast<std::uint8_t>(p.bestDir);
      trace->waveLevel[i] = h8[i];
    }
  }
}

template <bool RecordTrace>
void seedInitialWaveFromList(
    std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
    std::span<const std::pair<std::int32_t, std::int32_t>> uIList, std::int32_t w, std::int32_t h,
    std::vector<std::int8_t>& out,
    std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256>& buckets,
    SmartFillTrace* trace) {
  if constexpr (RecordTrace) {
    std::vector<std::pair<std::int32_t, std::int32_t>> sorted(uIList.begin(), uIList.end());
    std::sort(sorted.begin(), sorted.end());
    for (const auto& [y, x] : sorted) {
      seedWavePixel<true>(h8, lab0, w, h, x, y, out, buckets, trace);
    }
  } else {
    for (const auto& [y, x] : uIList) {
      seedWavePixel<false>(h8, lab0, w, h, x, y, out, buckets, trace);
    }
  }
}

template <bool RecordTrace>
void recordFloodTraceStep(std::size_t ci, std::size_t ni, std::int8_t nl, std::int32_t level,
                          FloodParentDir backDir, SmartFillTrace* trace) noexcept {
  if constexpr (RecordTrace) {
    if (nl == -1 && trace->bfsDist[ci] != SmartFillTrace::kUnreached) {
      trace->bfsDist[ni] = trace->bfsDist[ci] + 1;
      trace->parentDir[ni] = static_cast<std::uint8_t>(backDir);
      trace->waveLevel[ni] = static_cast<std::uint8_t>(level);
    }
  } else {
    (void)ci;
    (void)ni;
    (void)nl;
    (void)level;
    (void)backDir;
    (void)trace;
  }
}

template <bool RecordTrace>
void updateFloodNeighbor(std::size_t ci, std::size_t ni, std::int32_t ny, std::int32_t nx,
                         std::int8_t nl, std::int32_t level, FloodParentDir backDir,
                         std::vector<std::int8_t>& out,
                         std::vector<std::pair<std::int32_t, std::int32_t>>& pending,
                         SmartFillTrace* trace) {
  constexpr auto kNegWin = static_cast<std::int8_t>(-kFloodTiePrio);
  const std::int8_t v = out[ni];
  if (v == 0) {
    out[ni] = nl;
    pending.emplace_back(ny, nx);
    recordFloodTraceStep<RecordTrace>(ci, ni, nl, level, backDir, trace);
    return;
  }
  if (v < 0 && v != nl) {
    out[ni] = kNegWin;
    if constexpr (RecordTrace && kNegWin != -1) {
      trace->bfsDist[ni] = SmartFillTrace::kUnreached;
      trace->parentDir[ni] = static_cast<std::uint8_t>(FloodParentDir::None);
      trace->waveLevel[ni] = 0;
    }
    return;
  }
  if constexpr (RecordTrace) {
    if (v == -1 && nl == -1 && trace->bfsDist[ci] != SmartFillTrace::kUnreached &&
        trace->bfsDist[ci] + 1 < trace->bfsDist[ni]) {
      trace->bfsDist[ni] = trace->bfsDist[ci] + 1;
      trace->parentDir[ni] = static_cast<std::uint8_t>(backDir);
    }
  }
}

template <bool RecordTrace>
void expandFloodPixel(std::span<const std::uint8_t> uI, std::int32_t w, std::int32_t h,
                      std::int32_t x, std::int32_t y, std::int32_t level,
                      std::vector<std::int8_t>& out,
                      std::vector<std::pair<std::int32_t, std::int32_t>>& pending,
                      SmartFillTrace* trace) {
  const std::size_t ci = idx2d(x, y, w);
  const auto nl = static_cast<std::int8_t>(-out[ci]);
  for (const CardinalBackDir& de : kCardinalBackDirs) {
    const std::int32_t ny = y + de.dy;
    const std::int32_t nx = x + de.dx;
    if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, w);
    if (uI[ni] != 0) {
      updateFloodNeighbor<RecordTrace>(ci, ni, ny, nx, nl, level, de.backDir, out, pending, trace);
    }
  }
}

void commitPendingWave(
    std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t level,
    std::span<const std::pair<std::int32_t, std::int32_t>> pending, std::vector<std::int8_t>& out,
    std::vector<std::pair<std::int32_t, std::int32_t>>& nextFrontier,
    std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256>& buckets) {
  nextFrontier.clear();
  for (const auto& [y, x] : pending) {
    const std::size_t ni = idx2d(x, y, w);
    out[ni] = static_cast<std::int8_t>(-out[ni]);
    const std::int32_t hv = h8[ni];
    if (hv <= level) {
      nextFrontier.emplace_back(y, x);
    } else {
      buckets[static_cast<std::size_t>(hv)].emplace_back(y, x);
    }
  }
}

template <bool RecordTrace>
void drainOrderedFloodLevel(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> uI, std::int32_t w,
    std::int32_t h, std::int32_t level, std::vector<std::int8_t>& out,
    std::vector<std::pair<std::int32_t, std::int32_t>>& frontier,
    std::vector<std::pair<std::int32_t, std::int32_t>>& pending,
    std::vector<std::pair<std::int32_t, std::int32_t>>& nextFrontier,
    std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256>& buckets,
    SmartFillTrace* trace, const JobContext* job) {
  while (!frontier.empty()) {
    if (job != nullptr && job->cancelled()) {
      return;
    }
    pending.clear();
    for (const auto& [y, x] : frontier) {
      expandFloodPixel<RecordTrace>(uI, w, h, x, y, level, out, pending, trace);
    }
    commitPendingWave(h8, w, level, pending, out, nextFrontier, buckets);
    frontier.swap(nextFrontier);
  }
}

template <bool RecordTrace>
std::vector<std::int8_t> runOrderedFloodWithUIImpl(
    std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
    std::span<const std::uint8_t> uI,
    std::span<const std::pair<std::int32_t, std::int32_t>> uIList, std::int32_t w, std::int32_t h,
    SmartFillTrace* trace, const JobContext* job) {
  std::vector<std::int8_t> out(lab0.begin(), lab0.end());
  if ((job != nullptr && job->cancelled()) || uIList.empty()) {
    return out;
  }
  std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256> buckets;
  seedInitialWaveFromList<RecordTrace>(h8, lab0, uIList, w, h, out, buckets, trace);
  std::vector<std::pair<std::int32_t, std::int32_t>> frontier;
  std::vector<std::pair<std::int32_t, std::int32_t>> pending;
  std::vector<std::pair<std::int32_t, std::int32_t>> nextFrontier;
  for (std::int32_t level = 0; level < 255; ++level) {
    if (job != nullptr && job->cancelled()) {
      return out;
    }
    auto& bkt = buckets[static_cast<std::size_t>(level)];
    if (bkt.empty()) {
      continue;
    }
    frontier.swap(bkt);
    bkt.clear();
    drainOrderedFloodLevel<RecordTrace>(h8, uI, w, h, level, out, frontier, pending, nextFrontier,
                                        buckets, trace, job);
  }
  return out;
}

bool hasLab1Neighbor(std::span<const std::int8_t> lab0, std::int32_t w, std::int32_t h,
                     std::int32_t x, std::int32_t y) noexcept {
  for (const CardinalBackDir& de : kCardinalBackDirs) {
    const std::int32_t ny = y + de.dy;
    const std::int32_t nx = x + de.dx;
    if (ny >= 0 && ny < h && nx >= 0 && nx < w && lab0[idx2d(nx, ny, w)] == 1) {
      return true;
    }
  }
  return false;
}

struct SpillResult {
  std::int32_t spillLvl = 255;
  std::int32_t minInteriorLvl = 255;
  bool hitZero = false;
};

bool pushSpillNeighbors(
    std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h, std::int32_t x,
    std::int32_t y, std::int32_t lvl, std::vector<std::uint8_t>& vis,
    std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256>& buckets) {
  for (const CardinalBackDir& de : kCardinalBackDirs) {
    const std::int32_t ny = y + de.dy;
    const std::int32_t nx = x + de.dx;
    if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
      return true;
    }
    const std::size_t ni = idx2d(nx, ny, w);
    if (vis[ni] == 0 && h8[ni] < 255) {
      vis[ni] = 1;
      buckets[static_cast<std::size_t>(std::max<std::int32_t>(h8[ni], lvl))].emplace_back(ny, nx);
    }
  }
  return false;
}

SpillResult spillLevel(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                       std::int32_t sy, std::int32_t sx, std::int32_t visitBound) {
  const std::int32_t sVal = h8[idx2d(sx, sy, w)];
  std::vector<std::uint8_t> vis(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
  std::array<std::vector<std::pair<std::int32_t, std::int32_t>>, 256> buckets;
  vis[idx2d(sx, sy, w)] = 1;
  buckets[static_cast<std::size_t>(sVal)].emplace_back(sy, sx);
  std::int32_t curMax = sVal;
  std::int32_t minV = sVal;
  std::int32_t visitedCnt = 0;
  std::int32_t lvl = sVal;
  while (lvl < 255) {
    auto& q = buckets[static_cast<std::size_t>(lvl)];
    if (q.empty()) {
      ++lvl;
      continue;
    }
    const auto [y, x] = q.back();
    q.pop_back();
    curMax = std::max(curMax, lvl);
    const std::int32_t hv = h8[idx2d(x, y, w)];
    if (hv == 0) {
      return SpillResult{curMax, minV, true};
    }
    minV = std::min(minV, hv);
    if (++visitedCnt > visitBound) {
      return SpillResult{255, minV, false};
    }
    if (pushSpillNeighbors(h8, w, h, x, y, lvl, vis, buckets)) {
      return SpillResult{curMax, minV, true};
    }
  }
  return SpillResult{255, minV, false};
}

// AVX2-accelerated single-pass row-major O(N) square origin builder using L1-resident row buffers!
void computeSquareOriginsPair(std::span<const std::uint8_t> zeroM, std::int32_t w, std::int32_t h,
                              std::int32_t side, std::vector<std::uint8_t>& sqOrigin,
                              std::vector<std::uint8_t>& bigSqOrigin) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  sqOrigin.assign(n, 0);
  const std::int32_t bigSide = side + 1;
  const bool wantBig = (w >= bigSide && h >= bigSide);
  bigSqOrigin.assign(n, 0);
  const std::uint8_t* zPtr = zeroM.data();
  std::uint8_t* sqPtr = sqOrigin.data();
  std::uint8_t* bigPtr = bigSqOrigin.data();
  const std::size_t sw = static_cast<std::size_t>(w);

  if (side == 2) {
    // Ultra-fast specialized path for gap == 1 (side = 2, bigSide = 3)
    std::vector<std::uint8_t> h2Prev(sw, 0);
    std::vector<std::uint8_t> h2Cur(sw, 0);
    std::vector<std::uint8_t> h3Prev2(wantBig ? sw : 0, 0);
    std::vector<std::uint8_t> h3Prev1(wantBig ? sw : 0, 0);
    std::vector<std::uint8_t> h3Cur(wantBig ? sw : 0, 0);
    const std::int32_t lim2 = w - 1;
    const std::int32_t lim3 = wantBig ? (w - 2) : 0;
    for (std::int32_t y = 0; y < h; ++y) {
      const std::uint8_t* zRow = zPtr + static_cast<std::size_t>(y) * sw;
      std::uint8_t* c2 = h2Cur.data();
      std::uint8_t* c3 = wantBig ? h3Cur.data() : nullptr;
      std::int32_t x = 0;
#if defined(__AVX2__)
      for (; x + 32 <= lim3; x += 32) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zRow + x));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zRow + x + 1));
        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zRow + x + 2));
        const __m256i a2 = _mm256_and_si256(v0, v1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(c2 + x), a2);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(c3 + x), _mm256_and_si256(a2, v2));
      }
#endif
      for (; x < lim2; ++x) {
        const std::uint8_t a2 = zRow[x] & zRow[x + 1];
        c2[x] = a2;
        if (x < lim3) {
          c3[x] = a2 & zRow[x + 2];
        }
      }
      if (y >= 1) {
        std::uint8_t* sqDst = sqPtr + static_cast<std::size_t>(y - 1) * sw;
        const std::uint8_t* p2 = h2Prev.data();
        std::int32_t sx = 0;
#if defined(__AVX2__)
        for (; sx + 32 <= lim2; sx += 32) {
          const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + sx));
          const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(c2 + sx));
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(sqDst + sx), _mm256_and_si256(va, vb));
        }
#endif
        for (; sx < lim2; ++sx) {
          sqDst[sx] = p2[sx] & c2[sx];
        }
      }
      if (wantBig && y >= 2) {
        std::uint8_t* bigDst = bigPtr + static_cast<std::size_t>(y - 2) * sw;
        const std::uint8_t* p3a = h3Prev2.data();
        const std::uint8_t* p3b = h3Prev1.data();
        std::int32_t sx = 0;
#if defined(__AVX2__)
        for (; sx + 32 <= lim3; sx += 32) {
          const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3a + sx));
          const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3b + sx));
          const __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(c3 + sx));
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(bigDst + sx),
                              _mm256_and_si256(_mm256_and_si256(va, vb), vc));
        }
#endif
        for (; sx < lim3; ++sx) {
          bigDst[sx] = p3a[sx] & p3b[sx] & c3[sx];
        }
      }
      h2Prev.swap(h2Cur);
      if (wantBig) {
        h3Prev2.swap(h3Prev1);
        h3Prev1.swap(h3Cur);
      }
    }
    return;
  }

  std::vector<std::uint8_t> hSmall(sw, 0);
  std::vector<std::uint8_t> hBig(wantBig ? sw : 0, 0);
  std::vector<std::uint8_t> vRunSmall(sw, 0);
  std::vector<std::uint8_t> vRunBig(wantBig ? sw : 0, 0);
  const std::int32_t limSmall = w - side + 1;
  const std::int32_t limBig = wantBig ? (w - bigSide + 1) : 0;
  const std::uint8_t capSmall = static_cast<std::uint8_t>(std::min(side, 254));
  const std::uint8_t capBig = static_cast<std::uint8_t>(std::min(bigSide, 254));
  for (std::int32_t y = 0; y < h; ++y) {
    const std::uint8_t* zRow = zPtr + static_cast<std::size_t>(y) * sw;
    std::int32_t hR = 0;
    const bool canSmallY = (y + 1 >= side);
    const bool canBigY = wantBig && (y + 1 >= bigSide);
    std::uint8_t* sqDst = canSmallY ? (sqPtr + static_cast<std::size_t>(y - side + 1) * sw) : nullptr;
    std::uint8_t* bigDst = canBigY ? (bigPtr + static_cast<std::size_t>(y - bigSide + 1) * sw) : nullptr;
    if (side <= 254) {
      std::memset(hSmall.data(), 0, static_cast<std::size_t>(limSmall));
      if (wantBig) std::memset(hBig.data(), 0, static_cast<std::size_t>(limBig));
      for (std::int32_t x = 0; x < w; ++x) {
        if (zRow[x] != 0) {
          ++hR;
          if (hR >= side) hSmall[static_cast<std::size_t>(x - side + 1)] = 1;
          if (wantBig && hR >= bigSide) hBig[static_cast<std::size_t>(x - bigSide + 1)] = 1;
        } else {
          hR = 0;
        }
      }
      std::int32_t x = 0;
#if defined(__AVX2__)
      const __m256i vZero = _mm256_setzero_si256();
      const __m256i vOne = _mm256_set1_epi8(1);
      const __m256i vCapS = _mm256_set1_epi8(static_cast<char>(capSmall));
      const __m256i vCapB = _mm256_set1_epi8(static_cast<char>(capBig));
      for (; x + 32 <= limSmall; x += 32) {
        const __m256i hs = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hSmall.data() + x));
        const __m256i vs = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(vRunSmall.data() + x));
        const __m256i maskS = _mm256_cmpeq_epi8(hs, vOne);
        const __m256i nextS = _mm256_and_si256(_mm256_min_epu8(_mm256_adds_epu8(vs, vOne), vCapS), maskS);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(vRunSmall.data() + x), nextS);
        if (canSmallY) {
          const __m256i eqS = _mm256_and_si256(_mm256_cmpeq_epi8(nextS, vCapS), vOne);
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(sqDst + x), eqS);
        }
      }
#endif
      for (; x < limSmall; ++x) {
        if (hSmall[static_cast<std::size_t>(x)] != 0) {
          std::uint8_t nv = vRunSmall[static_cast<std::size_t>(x)];
          if (nv < capSmall) ++nv;
          vRunSmall[static_cast<std::size_t>(x)] = nv;
          if (canSmallY && nv >= capSmall) sqDst[x] = 1;
        } else {
          vRunSmall[static_cast<std::size_t>(x)] = 0;
        }
      }
      if (wantBig) {
        std::int32_t bx = 0;
#if defined(__AVX2__)
        for (; bx + 32 <= limBig; bx += 32) {
          const __m256i hb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hBig.data() + bx));
          const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(vRunBig.data() + bx));
          const __m256i maskB = _mm256_cmpeq_epi8(hb, vOne);
          const __m256i nextB = _mm256_and_si256(_mm256_min_epu8(_mm256_adds_epu8(vb, vOne), vCapB), maskB);
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(vRunBig.data() + bx), nextB);
          if (canBigY) {
            const __m256i eqB = _mm256_and_si256(_mm256_cmpeq_epi8(nextB, vCapB), vOne);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(bigDst + bx), eqB);
          }
        }
#endif
        for (; bx < limBig; ++bx) {
          if (hBig[static_cast<std::size_t>(bx)] != 0) {
            std::uint8_t nv = vRunBig[static_cast<std::size_t>(bx)];
            if (nv < capBig) ++nv;
            vRunBig[static_cast<std::size_t>(bx)] = nv;
            if (canBigY && nv >= capBig) bigDst[bx] = 1;
          } else {
            vRunBig[static_cast<std::size_t>(bx)] = 0;
          }
        }
      }
      continue;
    }
  }
}

std::optional<std::pair<std::int32_t, std::int32_t>> findSquareCoveringPixel(
    std::span<const std::uint8_t> sqOrigin, std::int32_t w, std::int32_t x, std::int32_t y,
    std::int32_t gap) noexcept {
  const std::int32_t oy0 = std::max(0, y - gap);
  const std::int32_t ox0 = std::max(0, x - gap);
  for (std::int32_t oy = oy0; oy <= y; ++oy) {
    for (std::int32_t ox = ox0; ox <= x; ++ox) {
      if (sqOrigin[idx2d(ox, oy, w)] != 0) {
        return std::pair<std::int32_t, std::int32_t>{ox, oy};
      }
    }
  }
  return std::nullopt;
}

std::optional<std::pair<std::int32_t, std::int32_t>> findStartGapSquare(
    std::span<const std::uint8_t> zeroM, std::span<const std::uint8_t> sqOrigin, std::int32_t w,
    std::int32_t h, std::int32_t sx, std::int32_t sy, std::int32_t gap) {
  if (const auto sq0 = findSquareCoveringPixel(sqOrigin, w, sx, sy, gap)) {
    return sq0;
  }
  if (gap <= 0) {
    return std::nullopt;
  }
  // Local window BFS of radius `gap` (at most 41x41 = 1.6 KB instead of 16 MB full canvas!).
  const std::int32_t wx0 = std::max(0, sx - gap);
  const std::int32_t wy0 = std::max(0, sy - gap);
  const std::int32_t wx1 = std::min(w, sx + gap + 1);
  const std::int32_t wy1 = std::min(h, sy + gap + 1);
  const std::int32_t ww = wx1 - wx0;
  const std::int32_t wh = wy1 - wy0;
  std::vector<std::int32_t> distWin(static_cast<std::size_t>(ww) * static_cast<std::size_t>(wh), -1);
  std::vector<std::pair<std::int32_t, std::int32_t>> qSeed;
  qSeed.reserve(256);
  distWin[idx2d(sx - wx0, sy - wy0, ww)] = 0;
  qSeed.emplace_back(sy, sx);
  std::size_t qHead = 0;
  while (qHead < qSeed.size()) {
    const auto [y, x] = qSeed[qHead++];
    if (const auto sq = findSquareCoveringPixel(sqOrigin, w, x, y, gap)) {
      return sq;
    }
    const std::int32_t d = distWin[idx2d(x - wx0, y - wy0, ww)];
    if (d >= gap) {
      continue;
    }
    for (const CardinalBackDir& de : kCardinalBackDirs) {
      const std::int32_t ny = y + de.dy;
      const std::int32_t nx = x + de.dx;
      if (ny >= wy0 && ny < wy1 && nx >= wx0 && nx < wx1 && zeroM[idx2d(nx, ny, w)] != 0) {
        const std::size_t wi = idx2d(nx - wx0, ny - wy0, ww);
        if (distWin[wi] < 0) {
          distWin[wi] = d + 1;
          qSeed.emplace_back(ny, nx);
        }
      }
    }
  }
  return std::nullopt;
}

struct GapRegionsScratch {
  std::vector<std::uint8_t> sqOrigin;
  std::vector<std::uint8_t> bigSqOrigin;
  std::vector<std::uint8_t> clickedSq;
  std::vector<std::uint8_t> outsideSq;
  std::vector<std::int8_t> dist;
  std::vector<std::uint8_t> outsideZone;
};

std::mutex& gapScratchPoolMutex() noexcept {
  static std::mutex m;
  return m;
}

std::vector<GapRegionsScratch>& gapScratchPoolStorage() noexcept {
  static std::vector<GapRegionsScratch> pool;
  return pool;
}

struct ScopedGapScratch {
  GapRegionsScratch buf;
  ScopedGapScratch() {
    std::lock_guard<std::mutex> lk(gapScratchPoolMutex());
    auto& pool = gapScratchPoolStorage();
    if (!pool.empty()) {
      buf = std::move(pool.back());
      pool.pop_back();
    }
  }
  ~ScopedGapScratch() {
    std::lock_guard<std::mutex> lk(gapScratchPoolMutex());
    auto& pool = gapScratchPoolStorage();
    if (pool.size() < 2) {
      pool.push_back(std::move(buf));
    }
  }
};

void stampAllGapSquaresAndGrow(std::span<const std::uint8_t> zeroM,
                               std::span<const std::uint8_t> clickedSq,
                               std::span<const std::uint8_t> outsideSq, std::int32_t w,
                               std::int32_t h, std::int32_t side, std::int32_t gap,
                               std::vector<std::int8_t>& dist, std::vector<std::int8_t>& lab) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  dist.assign(n, -1);
  std::int8_t* labPtr = lab.data();
  std::int8_t* distPtr = dist.data();
  const std::uint8_t* clkPtr = clickedSq.data();
  const std::uint8_t* outPtr = outsideSq.data();
  const std::size_t sw = static_cast<std::size_t>(w);

  // Zero-hDil fused 2D separable dilation using L1-resident row buffers + AVX2 uint8 countdown!
  std::vector<std::uint8_t> hRow1(sw, 0);
  std::vector<std::uint8_t> hRow2(sw, 0);
  std::vector<std::uint8_t> vRem1(sw, 0);
  std::vector<std::uint8_t> vRem2(sw, 0);
  const std::uint8_t side8 = static_cast<std::uint8_t>(std::min(side, 255));
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * sw;
    std::uint8_t* r1 = hRow1.data();
    std::uint8_t* r2 = hRow2.data();
    if (y + side <= h) {
      const std::uint8_t* cRow = clkPtr + rowOff;
      const std::uint8_t* oRow = outPtr + rowOff;
      if (side == 2) {
        r1[0] = (w >= 2 && cRow[0] != 0) ? 2 : 0;
        r2[0] = (w >= 2 && cRow[0] == 0 && oRow[0] != 0) ? 2 : 0;
        std::int32_t x = 1;
#if defined(__AVX2__)
        const __m256i vZero = _mm256_setzero_si256();
        const __m256i vTwo = _mm256_set1_epi8(2);
        for (; x + 32 <= w - 1; x += 32) {
          const __m256i c0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cRow + x - 1));
          const __m256i c1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cRow + x));
          const __m256i cOr = _mm256_or_si256(c0, c1);
          const __m256i o0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(oRow + x - 1));
          const __m256i o1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(oRow + x));
          const __m256i oOr = _mm256_or_si256(o0, o1);
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(r1 + x),
                              _mm256_andnot_si256(_mm256_cmpeq_epi8(cOr, vZero), vTwo));
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(r2 + x),
                              _mm256_andnot_si256(_mm256_cmpeq_epi8(oOr, vZero), vTwo));
        }
#endif
        for (; x < w; ++x) {
          const bool hasC = (cRow[x - 1] != 0) || (x + 1 < w && cRow[x] != 0);
          const bool hasO = (oRow[x - 1] != 0) || (x + 1 < w && oRow[x] != 0);
          r1[x] = hasC ? 2 : 0;
          r2[x] = hasO ? 2 : 0;
        }
      } else {
        std::int32_t rem1 = 0;
        std::int32_t rem2 = 0;
        for (std::int32_t x = 0; x < w; ++x) {
          if (x + side <= w) {
            if (cRow[x] != 0) rem1 = side;
            else if (oRow[x] != 0) rem2 = side;
          }
          r1[x] = rem1 > 0 ? (--rem1, side8) : 0;
          r2[x] = rem2 > 0 ? (--rem2, side8) : 0;
        }
      }
    } else {
      std::memset(r1, 0, sw);
      std::memset(r2, 0, sw);
    }

    std::int8_t* lRow = labPtr + rowOff;
    std::int8_t* dRow = distPtr + rowOff;
    std::uint8_t* vr1 = vRem1.data();
    std::uint8_t* vr2 = vRem2.data();
    std::int32_t x = 0;
#if defined(__AVX2__)
    const __m256i vZero = _mm256_setzero_si256();
    const __m256i vOne = _mm256_set1_epi8(1);
    const __m256i vTwo = _mm256_set1_epi8(2);
    const __m256i vNeg1 = _mm256_set1_epi8(-1);
    for (; x + 32 <= w; x += 32) {
      const __m256i cur1 = _mm256_max_epu8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(vr1 + x)),
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r1 + x)));
      const __m256i cur2 = _mm256_max_epu8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(vr2 + x)),
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r2 + x)));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(vr1 + x), _mm256_subs_epu8(cur1, vOne));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(vr2 + x), _mm256_subs_epu8(cur2, vOne));
      const __m256i nz1 = _mm256_andnot_si256(_mm256_cmpeq_epi8(cur1, vZero), vNeg1);
      const __m256i nz2 = _mm256_andnot_si256(_mm256_cmpeq_epi8(cur2, vZero), vNeg1);
      const __m256i anyNz = _mm256_or_si256(nz1, nz2);
      // kFloodTiePrio == 2: if nz2 -> 2, else if nz1 -> 1, else 0
      const __m256i vLab = _mm256_or_si256(_mm256_and_si256(nz2, vTwo),
                                           _mm256_andnot_si256(nz2, _mm256_and_si256(nz1, vOne)));
      const __m256i vDist = _mm256_andnot_si256(anyNz, vNeg1);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(lRow + x), vLab);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dRow + x), vDist);
    }
#endif
    for (; x < w; ++x) {
      std::uint8_t c1 = vr1[x] > r1[x] ? vr1[x] : r1[x];
      std::uint8_t c2 = vr2[x] > r2[x] ? vr2[x] : r2[x];
      vr1[x] = c1 > 0 ? static_cast<std::uint8_t>(c1 - 1) : 0;
      vr2[x] = c2 > 0 ? static_cast<std::uint8_t>(c2 - 1) : 0;
      if (c1 > 0 && c2 > 0) {
        lRow[x] = kFloodTiePrio;
        dRow[x] = 0;
      } else if (c1 > 0) {
        lRow[x] = 1;
        dRow[x] = 0;
      } else if (c2 > 0) {
        lRow[x] = 2;
        dRow[x] = 0;
      }
    }
  }

  // Push ONLY boundary stamped pixels (dist == 0 with an unlabeled zeroM cardinal neighbor).
  struct GrowNode {
    std::uint32_t ci;
    std::uint32_t x;
  };
  std::vector<GrowNode> qGrow;
  qGrow.reserve(16384);
  const std::uint8_t* zPtr = zeroM.data();
  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * sw;
    const std::int8_t* dCur = distPtr + rowOff;
    std::int32_t x = 0;
#if defined(__AVX2__)
    if (y > 0 && y + 1 < h) {
      const std::int8_t* dUp = dCur - sw;
      const std::int8_t* dDn = dCur + sw;
      const std::uint8_t* zUp = zPtr + rowOff - sw;
      const std::uint8_t* zCur = zPtr + rowOff;
      const std::uint8_t* zDn = zPtr + rowOff + sw;
      const __m256i vZero = _mm256_setzero_si256();
      // Check x=0 scalarly
      if (w > 0 && dCur[0] == 0) {
        if ((dUp[0] < 0 && zUp[0] != 0) || (dDn[0] < 0 && zDn[0] != 0) ||
            (w > 1 && dCur[1] < 0 && zCur[1] != 0)) {
          qGrow.push_back(GrowNode{static_cast<std::uint32_t>(rowOff), 0u});
        }
      }
      x = 1;
      for (; x + 32 < w; x += 32) {
        const __m256i vD = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dCur + x));
        const __m256i is0 = _mm256_cmpeq_epi8(vD, vZero);
        if (_mm256_testz_si256(is0, is0)) {
          continue;
        }
        // Check if any cardinal neighbor has dist == -1 (0xFF) AND zeroM != 0
        auto nbOpen = [&](const std::int8_t* dp, const std::uint8_t* zp) {
          const __m256i dn = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dp));
          const __m256i zn = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zp));
          return _mm256_and_si256(dn, _mm256_andnot_si256(_mm256_cmpeq_epi8(zn, vZero),
                                                          _mm256_set1_epi8(-1)));
        };
        const __m256i anyOpen = _mm256_or_si256(
            _mm256_or_si256(nbOpen(dUp + x, zUp + x), nbOpen(dDn + x, zDn + x)),
            _mm256_or_si256(nbOpen(dCur + x - 1, zCur + x - 1),
                            nbOpen(dCur + x + 1, zCur + x + 1)));
        const __m256i hit = _mm256_and_si256(is0, anyOpen);
        std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        while (m != 0U) {
          const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
          const std::int32_t cx = x + bit;
          qGrow.push_back(
              GrowNode{static_cast<std::uint32_t>(rowOff + static_cast<std::size_t>(cx)),
                       static_cast<std::uint32_t>(cx)});
          m &= m - 1U;
        }
      }
    }
#endif
    for (; x < w; ++x) {
      const std::size_t ci = rowOff + static_cast<std::size_t>(x);
      if (distPtr[ci] != 0) continue;
      if ((y > 0 && distPtr[ci - sw] < 0 && zPtr[ci - sw] != 0) ||
          (y + 1 < h && distPtr[ci + sw] < 0 && zPtr[ci + sw] != 0) ||
          (x > 0 && distPtr[ci - 1] < 0 && zPtr[ci - 1] != 0) ||
          (x + 1 < w && distPtr[ci + 1] < 0 && zPtr[ci + 1] != 0)) {
        qGrow.push_back(GrowNode{static_cast<std::uint32_t>(ci), static_cast<std::uint32_t>(x)});
      }
    }
  }

  const std::uint32_t uw = static_cast<std::uint32_t>(w);
  const std::uint32_t lastRowOff = static_cast<std::uint32_t>(h - 1) * uw;
  const std::int8_t gap8 = static_cast<std::int8_t>(std::min<std::int32_t>(gap, 120));
  std::size_t qHead = 0;
  while (qHead < qGrow.size()) {
    const GrowNode cur = qGrow[qHead++];
    const std::uint32_t ci = cur.ci;
    const std::int8_t cd = distPtr[ci];
    if (cd >= gap8) {
      continue;
    }
    const std::int8_t lbl = labPtr[ci];
    const std::int8_t nd = static_cast<std::int8_t>(cd + 1);
    const std::uint32_t x = cur.x;
    auto visitNb = [&](std::uint32_t ni, std::uint32_t nx) {
      if (zPtr[ni] == 0) return;
      if (distPtr[ni] < 0) {
        distPtr[ni] = nd;
        labPtr[ni] = lbl;
        if (nd < gap8) qGrow.push_back(GrowNode{ni, nx});
      } else if (distPtr[ni] == nd && labPtr[ni] != lbl) {
        labPtr[ni] = kFloodTiePrio;
      }
    };
    if (ci >= uw) visitNb(ci - uw, x);
    if (ci < lastRowOff) visitNb(ci + uw, x);
    if (x > 0u) visitNb(ci - 1u, x - 1u);
    if (x + 1u < uw) visitNb(ci + 1u, x + 1u);
  }
}

struct MicroPitSeed {
  bool found = false;
  std::int32_t seedX = 0;
  std::int32_t seedY = 0;
  std::int32_t spillCap = 255;
};

void tryMicroPitNeighbor(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                         std::int32_t nx, std::int32_t ny, std::int32_t sVal, std::int32_t& bestVal,
                         MicroPitSeed& best) {
  if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
    return;
  }
  const std::int32_t nv = h8[idx2d(nx, ny, w)];
  if (nv <= 0 || nv > sVal - 40) {
    return;
  }
  const SpillResult sp2 = spillLevel(h8, w, h, ny, nx, 256);
  const bool valid =
      (sp2.hitZero || sp2.spillLvl == 255) && sp2.spillLvl >= sVal && sp2.minInteriorLvl > 0;
  if (valid && (!best.found || nv < bestVal)) {
    bestVal = nv;
    best = MicroPitSeed{.found = true, .seedX = nx, .seedY = ny, .spillCap = sp2.spillLvl};
  }
}

MicroPitSeed resolveMicroPitSeed(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                                 std::int32_t sx, std::int32_t sy) {
  const std::int32_t sVal = h8[idx2d(sx, sy, w)];
  const SpillResult sp = spillLevel(h8, w, h, sy, sx, 4096);
  if ((sp.hitZero || sp.spillLvl == 255) && sp.spillLvl >= sVal + 12) {
    return MicroPitSeed{.found = true, .seedX = sx, .seedY = sy, .spillCap = sp.spillLvl};
  }
  MicroPitSeed best;
  std::int32_t bestVal = 256;
  for (const CardinalBackDir& de : kCardinalBackDirs) {
    tryMicroPitNeighbor(h8, w, h, sx + de.dx, sy + de.dy, sVal, bestVal, best);
  }
  return best;
}

void expandMicroPitFloor(std::span<const std::uint8_t> h8, std::span<const std::uint8_t> strictVal,
                         std::int32_t w, std::int32_t h, std::vector<std::uint8_t>& valleyFloor,
                         std::vector<std::pair<std::int32_t, std::int32_t>>& qv) {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> kNbrs = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  std::size_t qHead = 0;
  while (qHead < qv.size()) {
    const auto [y, x] = qv[qHead++];
    for (const auto& [dy, dx] : kNbrs) {
      const std::int32_t ny = y + dy;
      const std::int32_t nx = x + dx;
      if (ny < 0 || ny >= h || nx < 0 || nx >= w) {
        continue;
      }
      const std::size_t ni = idx2d(nx, ny, w);
      const bool diagOk =
          dy == 0 || dx == 0 || (h8[idx2d(nx, y, w)] > 0 && h8[idx2d(x, ny, w)] > 0);
      if (strictVal[ni] != 0 && valleyFloor[ni] == 0 && diagOk) {
        valleyFloor[ni] = 1;
        qv.emplace_back(ny, nx);
      }
    }
  }
}

void classifyMicroPitPixel(std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
                           std::span<const std::uint8_t> basin, std::int32_t w, std::int32_t h,
                           std::int32_t x, std::int32_t y, std::int32_t spillCap,
                           std::vector<std::uint8_t>& valleyFloor,
                           std::vector<std::uint8_t>& strictVal,
                           std::vector<std::pair<std::int32_t, std::int32_t>>& qv) {
  const std::size_t i = idx2d(x, y, w);
  const std::int32_t hv = h8[i];
  const std::int32_t up = paddedH8(h8, w, h, x, y - 1, 255);
  const std::int32_t dn = paddedH8(h8, w, h, x, y + 1, 255);
  const std::int32_t lf = paddedH8(h8, w, h, x - 1, y, 255);
  const std::int32_t rt = paddedH8(h8, w, h, x + 1, y, 255);
  const bool weakMin = (hv <= up && hv <= dn) || (hv <= lf && hv <= rt);
  if (basin[i] != 0 && (zeroM[i] != 0 || weakMin)) {
    valleyFloor[i] = 1;
    qv.emplace_back(y, x);
  }
  const bool strictMin = (hv < up && hv < dn) || (hv < lf && hv < rt);
  if (hv > 0 && hv < spillCap && strictMin) {
    strictVal[i] = 1;
  }
}

void seedMicroPitMasks(std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
                       std::span<const std::uint8_t> basin, std::int32_t w, std::int32_t h,
                       std::int32_t spillCap, std::vector<std::uint8_t>& valleyFloor,
                       std::vector<std::uint8_t>& strictVal,
                       std::vector<std::pair<std::int32_t, std::int32_t>>& qv) {
  for (std::int32_t y = 0; y < h; ++y) {
    for (std::int32_t x = 0; x < w; ++x) {
      classifyMicroPitPixel(h8, zeroM, basin, w, h, x, y, spillCap, valleyFloor, strictVal, qv);
    }
  }
}

void assignMicroPitLabels(std::span<const std::uint8_t> zeroM, std::span<const std::uint8_t> vm,
                          std::span<const std::uint8_t> valleyFloor,
                          std::span<const std::uint8_t> bgO, bool hasAa,
                          std::vector<std::int8_t>& lab) noexcept {
  for (std::size_t i = 0; i < lab.size(); ++i) {
    if (zeroM[i] != 0 || (hasAa && vm[i] != 0 && valleyFloor[i] == 0)) {
      lab[i] = 2;
    }
    if (valleyFloor[i] != 0) {
      lab[i] = 1;
    }
    if (!bgO.empty() && bgO[i] != 0 && lab[i] == 0) {
      lab[i] = 2;
    }
  }
}

void seedOpenUIFrontier(std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
                        std::int32_t width, std::int32_t height, std::vector<std::uint8_t>& uI,
                        std::vector<std::pair<std::int32_t, std::int32_t>>& q) {
  const std::uint8_t* hPtr = h8.data();
  const std::int8_t* lPtr = lab0.data();
  std::uint8_t* uPtr = uI.data();
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  const __m256i v255 = _mm256_set1_epi8(static_cast<char>(0xFF));
#endif
  for (std::int32_t y = 0; y < height; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    const std::uint8_t* hRow = hPtr + rowOff;
    const std::int8_t* lRow = lPtr + rowOff;
    std::int32_t x = 0;
#if defined(__AVX2__)
    for (; x + 32 <= width; x += 32) {
      const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lRow + x));
      const __m256i vIs0 = _mm256_cmpeq_epi8(vL, vZero);
      if (_mm256_testz_si256(vIs0, vIs0)) {
        continue;
      }
      const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hRow + x));
      const __m256i vOpen = _mm256_andnot_si256(_mm256_cmpeq_epi8(vH, v255), vIs0);
      std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vOpen));
      while (m != 0U) {
        const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
        const std::int32_t cx = x + bit;
        if (hasLab1Neighbor(lab0, width, height, cx, y)) {
          uPtr[rowOff + static_cast<std::size_t>(cx)] = 1;
          q.emplace_back(y, cx);
        }
        m &= m - 1U;
      }
    }
#endif
    for (; x < width; ++x) {
      const std::size_t i = rowOff + static_cast<std::size_t>(x);
      if (hRow[x] < 255 && lRow[x] == 0 && hasLab1Neighbor(lab0, width, height, x, y)) {
        uPtr[i] = 1;
        q.emplace_back(y, x);
      }
    }
  }
}

}  // namespace

std::optional<std::vector<std::int8_t>> computeGapClosedRegions(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
    std::span<const std::uint8_t> bgO, std::int32_t w, std::int32_t h, std::int32_t sx,
    std::int32_t sy, std::int32_t gap, SmartFillTrace* trace) {
  const std::int32_t side = gap + 1;
  if (side <= 1 || w < side || h < side || zeroM[idx2d(sx, sy, w)] == 0) {
    return std::nullopt;
  }
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  ScopedGapScratch scopedGap;
  std::vector<std::uint8_t>& sqOrigin = scopedGap.buf.sqOrigin;
  std::vector<std::uint8_t>& bigSqOrigin = scopedGap.buf.bigSqOrigin;
  computeSquareOriginsPair(zeroM, w, h, side, sqOrigin, bigSqOrigin);
  const auto startSq = findStartGapSquare(zeroM, sqOrigin, w, h, sx, sy, gap);
  if (!startSq.has_value()) {
    return std::nullopt;
  }

  // Fix 3A: Corridor-wall-continuity sqOrigin flood shared identically by clickedSq & outsideSq
  // so both partition the exact same D4-symmetric undirected graph (diagonal + slanted k=2..min(side,3)).
  const std::int32_t maxOx = w - side;
  const std::int32_t maxOy = h - side;
  const std::uint8_t* zPtr = zeroM.data();
  const std::uint8_t* sqPtr = sqOrigin.data();
  const std::int32_t maxSlantK = std::min<std::int32_t>(side, 3);
  auto isWall = [&](std::int32_t px, std::int32_t py) noexcept -> bool {
    return px >= 0 && px < w && py >= 0 && py < h && zPtr[idx2d(px, py, w)] == 0;
  };
  auto canStepDiagSq = [&](std::int32_t ox, std::int32_t oy, std::int32_t dx,
                           std::int32_t dy) noexcept -> bool {
    const std::int32_t p1x = ox + (dx > 0 ? side : -1);
    const std::int32_t p1y = oy + (dy > 0 ? 0 : side - 1);
    if (!isWall(p1x, p1y)) return false;
    if (!(isWall(p1x - dx, p1y - dy) || isWall(p1x, p1y - dy))) return false;
    if (!(isWall(p1x + dx, p1y + dy) || isWall(p1x + dx, p1y))) return false;
    const std::int32_t p2x = ox + (dx > 0 ? 0 : side - 1);
    const std::int32_t p2y = oy + (dy > 0 ? side : -1);
    if (!isWall(p2x, p2y)) return false;
    if (!(isWall(p2x - dx, p2y - dy) || isWall(p2x - dx, p2y))) return false;
    if (!(isWall(p2x + dx, p2y + dy) || isWall(p2x, p2y + dy))) return false;
    return true;
  };
  auto canStepHSlantSq = [&](std::int32_t ox, std::int32_t oy, std::int32_t k, std::int32_t sxn,
                             std::int32_t syn) noexcept -> bool {
    const std::int32_t xu = ox + (sxn > 0 ? side : -1);
    const std::int32_t yu = oy + (syn > 0 ? 0 : side - 1);
    if (!isWall(xu - sxn, yu - syn)) return false;
    for (std::int32_t t = 0; t < k; ++t) {
      if (!isWall(xu + (t * sxn), yu)) return false;
    }
    if (!(isWall(xu + (k * sxn), yu) || isWall(xu + (k * sxn), yu + syn))) return false;
    const std::int32_t xl = ox + (sxn > 0 ? (k - 1) : (side - k));
    const std::int32_t yl = oy + (syn > 0 ? side : -1);
    if (!isWall(xl + sxn, yl + syn)) return false;
    for (std::int32_t t = 0; t < k; ++t) {
      if (!isWall(xl - (t * sxn), yl)) return false;
    }
    if (!(isWall(xl - (k * sxn), yl) || isWall(xl - (k * sxn), yl - syn))) return false;
    return true;
  };
  auto canStepVSlantSq = [&](std::int32_t ox, std::int32_t oy, std::int32_t k, std::int32_t sxn,
                             std::int32_t syn) noexcept -> bool {
    const std::int32_t yu = oy + (syn > 0 ? side : -1);
    const std::int32_t xu = ox + (sxn > 0 ? 0 : side - 1);
    if (!isWall(xu - sxn, yu - syn)) return false;
    for (std::int32_t t = 0; t < k; ++t) {
      if (!isWall(xu, yu + (t * syn))) return false;
    }
    if (!(isWall(xu, yu + (k * syn)) || isWall(xu + sxn, yu + (k * syn)))) return false;
    const std::int32_t yl = oy + (syn > 0 ? (k - 1) : (side - k));
    const std::int32_t xl = ox + (sxn > 0 ? side : -1);
    if (!isWall(xl + sxn, yl + syn)) return false;
    for (std::int32_t t = 0; t < k; ++t) {
      if (!isWall(xl, yl - (t * syn))) return false;
    }
    if (!(isWall(xl, yl - (k * syn)) || isWall(xl - sxn, yl - (k * syn)))) return false;
    return true;
  };

  struct SqSpan {
    std::int32_t y;
    std::int32_t x0;
    std::int32_t x1;
    std::int32_t py;
    std::int32_t plx;
    std::int32_t prx;
  };
  std::vector<SqSpan> sqStack;
  sqStack.reserve(4096);

  auto floodSqCorridor = [&](std::int32_t sx0, std::int32_t sy0, const std::uint8_t* exclPtr,
                             std::uint8_t* dstPtr) {
    sqStack.clear();
    sqStack.push_back(SqSpan{sy0, sx0, sx0, -1, 0, -1});
    auto tryPushPt = [&](std::int32_t nx, std::int32_t ny) {
      if (nx < 0 || nx > maxOx || ny < 0 || ny > maxOy) return;
      const std::size_t ni = idx2d(nx, ny, w);
      if (sqPtr[ni] != 0 && dstPtr[ni] == 0 && (exclPtr == nullptr || exclPtr[ni] == 0)) {
        sqStack.push_back(SqSpan{ny, nx, nx, -1, 0, -1});
      }
    };
    auto checkBoundaryCorridor = [&](std::int32_t ox, std::int32_t oy) {
      // Only pixels where at least one cardinal neighbor is blocked can start a corridor step.
      const bool bL = (ox == 0) || sqPtr[idx2d(ox - 1, oy, w)] == 0;
      const bool bR = (ox == maxOx) || sqPtr[idx2d(ox + 1, oy, w)] == 0;
      const bool bU = (oy == 0) || sqPtr[idx2d(ox, oy - 1, w)] == 0;
      const bool bD = (oy == maxOy) || sqPtr[idx2d(ox, oy + 1, w)] == 0;
      if (!(bL || bR || bU || bD)) return;
      for (const std::int32_t dy : {-1, 1}) {
        const std::int32_t ny = oy + dy;
        if (ny < 0 || ny > maxOy) continue;
        const bool bY = (dy < 0) ? bU : bD;
        for (const std::int32_t dx : {-1, 1}) {
          const std::int32_t nx = ox + dx;
          const bool bX = (dx < 0) ? bL : bR;
          if (nx >= 0 && nx <= maxOx && (bX || bY)) {
            const std::size_t ni = idx2d(nx, ny, w);
            if (sqPtr[ni] != 0 && dstPtr[ni] == 0 && (exclPtr == nullptr || exclPtr[ni] == 0) &&
                canStepDiagSq(ox, oy, dx, dy)) {
              sqStack.push_back(SqSpan{ny, nx, nx, -1, 0, -1});
            }
          }
          for (std::int32_t k = 2; k <= maxSlantK; ++k) {
            const std::int32_t hx = ox + (k * dx);
            if (bX && hx >= 0 && hx <= maxOx) {
              const std::size_t hi = idx2d(hx, ny, w);
              if (sqPtr[hi] != 0 && dstPtr[hi] == 0 && (exclPtr == nullptr || exclPtr[hi] == 0) &&
                  canStepHSlantSq(ox, oy, k, dx, dy)) {
                sqStack.push_back(SqSpan{ny, hx, hx, -1, 0, -1});
              }
            }
            const std::int32_t vy = oy + (k * dy);
            if (bY && nx >= 0 && nx <= maxOx && vy >= 0 && vy <= maxOy) {
              const std::size_t vi = idx2d(nx, vy, w);
              if (sqPtr[vi] != 0 && dstPtr[vi] == 0 && (exclPtr == nullptr || exclPtr[vi] == 0) &&
                  canStepVSlantSq(ox, oy, k, dx, dy)) {
                sqStack.push_back(SqSpan{vy, nx, nx, -1, 0, -1});
              }
            }
          }
        }
      }
    };
    while (!sqStack.empty()) {
      const SqSpan sp = sqStack.back();
      sqStack.pop_back();
      const std::size_t rowOff = static_cast<std::size_t>(sp.y) * static_cast<std::size_t>(w);
      const std::uint8_t* sRow = sqPtr + rowOff;
      const std::uint8_t* eRow = exclPtr ? (exclPtr + rowOff) : nullptr;
      std::uint8_t* dRow = dstPtr + rowOff;
      std::int32_t x = sp.x0;
      while (x <= sp.x1) {
        if (sRow[x] == 0 || dRow[x] != 0 || (eRow != nullptr && eRow[x] != 0)) {
          ++x;
          continue;
        }
        std::int32_t lx = x;
        while (lx > 0 && sRow[lx - 1] != 0 && dRow[lx - 1] == 0 &&
               (eRow == nullptr || eRow[lx - 1] == 0)) {
          --lx;
        }
        std::int32_t rx = x;
#if defined(__AVX2__)
        const __m256i vZero = _mm256_setzero_si256();
        while (rx + 32 <= maxOx) {
          const __m256i vS = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sRow + rx + 1));
          const __m256i vD = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dRow + rx + 1));
          const __m256i vOcc =
              eRow != nullptr
                  ? _mm256_or_si256(vD, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(eRow + rx + 1)))
                  : vD;
          const __m256i vBad = _mm256_or_si256(
              _mm256_cmpeq_epi8(vS, vZero),
              _mm256_andnot_si256(_mm256_cmpeq_epi8(vOcc, vZero), _mm256_set1_epi8(-1)));
          const std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vBad));
          if (m == 0U) {
            rx += 32;
          } else {
            rx += static_cast<std::int32_t>(std::countr_zero(m));
            break;
          }
        }
#endif
        while (rx < maxOx && sRow[rx + 1] != 0 && dRow[rx + 1] == 0 &&
               (eRow == nullptr || eRow[rx + 1] == 0)) {
          ++rx;
        }
        std::memset(dRow + lx, 1, static_cast<std::size_t>(rx - lx + 1));
        auto pushRow = [&](std::int32_t ny) {
          if (ny < 0 || ny > maxOy) return;
          if (ny != sp.py || sp.prx < sp.plx) {
            sqStack.push_back(SqSpan{ny, lx, rx, sp.y, lx, rx});
          } else {
            if (lx < sp.plx) sqStack.push_back(SqSpan{ny, lx, std::min(rx, sp.plx - 1), sp.y, lx, rx});
            if (rx > sp.prx) sqStack.push_back(SqSpan{ny, std::max(lx, sp.prx + 1), rx, sp.y, lx, rx});
          }
        };
        pushRow(sp.y - 1);
        pushRow(sp.y + 1);
        // Check diagonal & slanted corridor links ONLY on span endpoints + pixels touching vertical walls
        checkBoundaryCorridor(lx, sp.y);
        if (rx != lx) {
          checkBoundaryCorridor(rx, sp.y);
        }
        const std::uint8_t* upRow = (sp.y > 0) ? (sRow - w) : nullptr;
        const std::uint8_t* dnRow = (sp.y < maxOy) ? (sRow + w) : nullptr;
        std::int32_t bx = lx + 1;
#if defined(__AVX2__)
        if (upRow != nullptr && dnRow != nullptr) {
          const __m256i vZeroB = _mm256_setzero_si256();
          for (; bx + 32 <= rx; bx += 32) {
            const __m256i vU = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(upRow + bx));
            const __m256i vDn = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dnRow + bx));
            const __m256i vWall = _mm256_or_si256(_mm256_cmpeq_epi8(vU, vZeroB),
                                                  _mm256_cmpeq_epi8(vDn, vZeroB));
            std::uint32_t wm = static_cast<std::uint32_t>(_mm256_movemask_epi8(vWall));
            while (wm != 0U) {
              checkBoundaryCorridor(bx + static_cast<std::int32_t>(std::countr_zero(wm)), sp.y);
              wm &= wm - 1U;
            }
          }
        }
#endif
        for (; bx < rx; ++bx) {
          if (upRow == nullptr || dnRow == nullptr || upRow[bx] == 0 || dnRow[bx] == 0) {
            checkBoundaryCorridor(bx, sp.y);
          }
        }
        (void)tryPushPt;
        x = rx + 1;
      }
    }
  };

  std::vector<std::uint8_t>& clickedSq = scopedGap.buf.clickedSq;
  clickedSq.assign(n, 0);
  floodSqCorridor(startSq->first, startSq->second, nullptr, clickedSq.data());

  // Seeded corridor flood for outsideSq over the exact same undirected graph
  std::vector<std::uint8_t>& outsideSq = scopedGap.buf.outsideSq;
  outsideSq.assign(n, 0);
  {
    const std::uint8_t* clkPtr = clickedSq.data();
    const std::uint8_t* bigPtr = bigSqOrigin.data();
    std::uint8_t* outPtr = outsideSq.data();
    for (std::int32_t oy = 0; oy <= maxOy; ++oy) {
      const std::size_t rowOff = static_cast<std::size_t>(oy) * static_cast<std::size_t>(w);
      const std::uint8_t* sRow = sqPtr + rowOff;
      const std::uint8_t* cRow = clkPtr + rowOff;
      const std::uint8_t* bRow = bigPtr + rowOff;
      const std::uint8_t* oRow = outPtr + rowOff;
      const bool borderRow = (oy == 0 || oy == maxOy);
      if (borderRow) {
        for (std::int32_t ox = 0; ox <= maxOx; ++ox) {
          if (sRow[ox] != 0 && cRow[ox] == 0 && oRow[ox] == 0) {
            floodSqCorridor(ox, oy, clkPtr, outPtr);
          }
        }
      } else {
        if (sRow[0] != 0 && cRow[0] == 0 && oRow[0] == 0) floodSqCorridor(0, oy, clkPtr, outPtr);
        if (sRow[maxOx] != 0 && cRow[maxOx] == 0 && oRow[maxOx] == 0) {
          floodSqCorridor(maxOx, oy, clkPtr, outPtr);
        }
        std::int32_t ox = 1;
#if defined(__AVX2__)
        const __m256i vZero = _mm256_setzero_si256();
        for (; ox + 32 <= maxOx; ox += 32) {
          const __m256i vB = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(bRow + ox));
          if (_mm256_testz_si256(vB, vB)) {
            continue;
          }
          const __m256i vC = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cRow + ox));
          const __m256i vO = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(oRow + ox));
          const __m256i vCand = _mm256_and_si256(
              _mm256_andnot_si256(_mm256_cmpeq_epi8(vB, vZero), _mm256_set1_epi8(-1)),
              _mm256_cmpeq_epi8(_mm256_or_si256(vC, vO), vZero));
          std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vCand));
          while (m != 0U) {
            const std::int32_t bit = static_cast<std::int32_t>(std::countr_zero(m));
            const std::int32_t cx = ox + bit;
            if (sRow[cx] != 0 && oRow[cx] == 0) {
              floodSqCorridor(cx, oy, clkPtr, outPtr);
            }
            m &= m - 1U;
          }
        }
#endif
        for (; ox < maxOx; ++ox) {
          if (bRow[ox] != 0 && sRow[ox] != 0 && cRow[ox] == 0 && oRow[ox] == 0) {
            floodSqCorridor(ox, oy, clkPtr, outPtr);
          }
        }
      }
    }
  }
  std::vector<std::int8_t> lab(n, 0);
  stampAllGapSquaresAndGrow(zeroM, clickedSq, outsideSq, w, h, side, gap, scopedGap.buf.dist, lab);

  // Fix 3B: Compute hasAa and vm BEFORE sealed-pocket recovery so AA valley tips never get
  // prematurely stamped lab=2 (O) before vm connects them to lab=1!
  bool hasAa = false;
  {
    const std::uint8_t* hPtr = h8.data();
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i vZero = _mm256_setzero_si256();
    const __m256i v255 = _mm256_set1_epi8(static_cast<char>(0xFF));
    for (; i + 32 <= n; i += 32) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hPtr + i));
      if (_mm256_movemask_epi8(
              _mm256_or_si256(_mm256_cmpeq_epi8(v, vZero), _mm256_cmpeq_epi8(v, v255))) != -1) {
        hasAa = true;
        break;
      }
    }
#endif
    if (!hasAa) {
      for (; i < n; ++i) {
        if (hPtr[i] > 0 && hPtr[i] < 255) {
          hasAa = true;
          break;
        }
      }
    }
  }
  const std::vector<std::uint8_t> vm = hasAa ? computeValleyMask(h8, w, h) : std::vector<std::uint8_t>{};
  const bool hasVm = !vm.empty();
  const std::uint8_t* vmPtr = hasVm ? vm.data() : nullptr;
  const std::uint8_t* bgPtr = bgO.empty() ? nullptr : bgO.data();

  auto isPassable = [&](std::size_t ci) noexcept -> bool {
    return lab[ci] == 0 && (zPtr[ci] != 0 || (hasVm && vmPtr[ci] != 0));
  };

  // Pass 1: Conservative outsideZone flood via undirected canStepRegionPixel (with inline cardinal-zero fast path)
  std::vector<std::uint8_t>& outsideZone = scopedGap.buf.outsideZone;
  bool outsideZoneInit = false;
  std::vector<std::pair<std::int32_t, std::int32_t>> qPass;
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> kNbr8 = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};

  auto checkOutsideSeed = [&](std::int32_t x, std::int32_t y, std::size_t ci) {
    bool isOutSeed = (x == 0 || x + 1 == w || y == 0 || y + 1 == h) ||
                     (bgPtr != nullptr && bgPtr[ci] != 0);
    if (!isOutSeed) {
      const bool cZero = (zPtr[ci] != 0);
      for (const auto& [dy, dx] : kNbr8) {
        const std::int32_t nx = x + dx;
        const std::int32_t ny = y + dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (lab[ni] == 2 &&
            (((dx == 0 || dy == 0) && cZero && zPtr[ni] != 0) ||
             canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, x, y, dx, dy) ||
             canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, nx, ny, -dx, -dy))) {
          isOutSeed = true;
          break;
        }
      }
    }
    if (isOutSeed) {
      if (!outsideZoneInit) {
        outsideZone.assign(n, 0);
        outsideZoneInit = true;
        qPass.reserve(4096);
      }
      if (outsideZone[ci] == 0) {
        outsideZone[ci] = 1;
        qPass.emplace_back(x, y);
      }
    }
  };

  {
    const std::int8_t* lPtr = lab.data();
    for (std::int32_t y = 0; y < h; ++y) {
      const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
      std::int32_t x = 0;
#if defined(__AVX2__)
      const __m256i vZero = _mm256_setzero_si256();
      for (; x + 32 <= w; x += 32) {
        const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lPtr + rowOff + x));
        const __m256i vL0 = _mm256_cmpeq_epi8(vL, vZero);
        if (_mm256_testz_si256(vL0, vL0)) continue;
        const __m256i vZ = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zPtr + rowOff + x));
        const __m256i vP =
            hasVm ? _mm256_or_si256(vZ, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                                            vmPtr + rowOff + x)))
                  : vZ;
        const __m256i vCand = _mm256_and_si256(
            vL0, _mm256_andnot_si256(_mm256_cmpeq_epi8(vP, vZero), _mm256_set1_epi8(-1)));
        std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vCand));
        while (m != 0U) {
          const std::int32_t cx = x + static_cast<std::int32_t>(std::countr_zero(m));
          checkOutsideSeed(cx, y, rowOff + static_cast<std::size_t>(cx));
          m &= m - 1U;
        }
      }
#endif
      for (; x < w; ++x) {
        const std::size_t ci = rowOff + static_cast<std::size_t>(x);
        if (isPassable(ci)) {
          checkOutsideSeed(x, y, ci);
        }
      }
    }
    std::size_t qHead = 0;
    while (qHead < qPass.size()) {
      const auto [cx, cy] = qPass[qHead++];
      const bool cZero = (zPtr[idx2d(cx, cy, w)] != 0);
      for (const auto& [dy, dx] : kNbr8) {
        const std::int32_t nx = cx + dx;
        const std::int32_t ny = cy + dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (outsideZone[ni] != 0 || !isPassable(ni)) continue;
        if (((dx == 0 || dy == 0) && cZero && zPtr[ni] != 0) ||
            canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, cx, cy, dx, dy) ||
            canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, nx, ny, -dx, -dy)) {
          outsideZone[ni] = 1;
          qPass.emplace_back(nx, ny);
        }
      }
    }
  }

  // Pass 2: Interior lab = 1 recovery into passable && !outsideZone via exact canStepRegionPixel
  {
    qPass.clear();
    const std::int8_t* lPtr = lab.data();
    const std::uint8_t* ozPtr = outsideZoneInit ? outsideZone.data() : nullptr;
    auto checkInSeed = [&](std::int32_t x, std::int32_t y, std::size_t ci) {
      if (ozPtr != nullptr && ozPtr[ci] != 0) return;
      const bool cZero = (zPtr[ci] != 0);
      for (const auto& [dy, dx] : kNbr8) {
        const std::int32_t nx = x + dx;
        const std::int32_t ny = y + dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (lab[ni] == 1 &&
            (((dx == 0 || dy == 0) && cZero && zPtr[ni] != 0) ||
             canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, nx, ny, -dx, -dy))) {
          lab[ci] = 1;
          qPass.emplace_back(x, y);
          return;
        }
      }
    };
    for (std::int32_t y = 0; y < h; ++y) {
      const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
      std::int32_t x = 0;
#if defined(__AVX2__)
      const __m256i vZero = _mm256_setzero_si256();
      for (; x + 32 <= w; x += 32) {
        const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lPtr + rowOff + x));
        const __m256i vL0 = _mm256_cmpeq_epi8(vL, vZero);
        if (_mm256_testz_si256(vL0, vL0)) continue;
        const __m256i vZ = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zPtr + rowOff + x));
        const __m256i vP =
            hasVm ? _mm256_or_si256(vZ, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                                            vmPtr + rowOff + x)))
                  : vZ;
        __m256i vCand = _mm256_and_si256(
            vL0, _mm256_andnot_si256(_mm256_cmpeq_epi8(vP, vZero), _mm256_set1_epi8(-1)));
        if (ozPtr != nullptr) {
          const __m256i vOz =
              _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ozPtr + rowOff + x));
          vCand = _mm256_and_si256(vCand, _mm256_cmpeq_epi8(vOz, vZero));
        }
        std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vCand));
        while (m != 0U) {
          const std::int32_t cx = x + static_cast<std::int32_t>(std::countr_zero(m));
          const std::size_t ci = rowOff + static_cast<std::size_t>(cx);
          if (lab[ci] == 0) {
            checkInSeed(cx, y, ci);
          }
          m &= m - 1U;
        }
      }
#endif
      for (; x < w; ++x) {
        const std::size_t ci = rowOff + static_cast<std::size_t>(x);
        if (isPassable(ci)) {
          checkInSeed(x, y, ci);
        }
      }
    }
    std::size_t qHead = 0;
    while (qHead < qPass.size()) {
      const auto [cx, cy] = qPass[qHead++];
      const bool cZero = (zPtr[idx2d(cx, cy, w)] != 0);
      for (const auto& [dy, dx] : kNbr8) {
        const std::int32_t nx = cx + dx;
        const std::int32_t ny = cy + dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (!isPassable(ni) || (ozPtr != nullptr && ozPtr[ni] != 0)) continue;
        if (((dx == 0 || dy == 0) && cZero && zPtr[ni] != 0) ||
            canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, cx, cy, dx, dy)) {
          lab[ni] = 1;
          qPass.emplace_back(nx, ny);
        }
      }
    }
  }

  // Fix 4: Rescue tiny trapped interior h8==0 specks in soft/textured acute tips before O-stamping
  // and resume Stage 2 zero/vm flooding from rescued specks (respecting outsideZone).
  if (hasAa) {
    const std::span<const std::uint8_t> ozSpan =
        outsideZoneInit ? std::span<const std::uint8_t>(outsideZone)
                        : std::span<const std::uint8_t>{};
    rescueTrappedZeroSpecks(lab, h8, vm, bgO, ozSpan, w, h, hasAa);
  }

  // Stamp remaining unreached zeroM / bgO pixels as lab = 2 (leave remaining vm && h8>0 as 0)
  {
    std::int8_t* lPtr = lab.data();
    if (bgPtr == nullptr) {
      std::size_t i = 0;
#if defined(__AVX2__)
      const __m256i vZero = _mm256_setzero_si256();
      const __m256i vTwo = _mm256_set1_epi8(2);
      for (; i + 32 <= n; i += 32) {
        const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lPtr + i));
        const __m256i vZ = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(zPtr + i));
        const __m256i vSet = _mm256_and_si256(
            _mm256_cmpeq_epi8(vL, vZero),
            _mm256_andnot_si256(_mm256_cmpeq_epi8(vZ, vZero), _mm256_set1_epi8(-1)));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(lPtr + i),
                            _mm256_or_si256(vL, _mm256_and_si256(vSet, vTwo)));
      }
#endif
      for (; i < n; ++i) {
        if (lPtr[i] == 0 && zPtr[i] != 0) lPtr[i] = 2;
      }
    } else {
      for (std::size_t i = 0; i < n; ++i) {
        if (lPtr[i] == 0 && (zPtr[i] != 0 || bgPtr[i] != 0)) {
          lPtr[i] = 2;
        }
      }
    }
  }
  if (trace != nullptr) {
    recordInteriorTrace(*trace, lab, h8, w, h, sx, sy);
  }
  return lab;
}

std::vector<std::int8_t> computeMicroPitFallback(std::span<const std::uint8_t> h8,
                                                 std::span<const std::uint8_t> zeroM,
                                                 std::span<const std::uint8_t> vm,
                                                 std::span<const std::uint8_t> bgO, std::int32_t w,
                                                 std::int32_t h, std::int32_t sx, std::int32_t sy,
                                                 bool hasAa, SmartFillTrace* trace) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::int8_t> lab(n, 0);
  const MicroPitSeed pit = resolveMicroPitSeed(h8, w, h, sx, sy);
  if (!pit.found) {
    return lab;
  }
  std::vector<std::uint8_t> leCap(n, 0);
  for (std::size_t i = 0; i < n; ++i) {
    leCap[i] = h8[i] <= pit.spillCap - 1 ? 1 : 0;
  }
  const std::vector<std::uint8_t> basin = spanFloodMask(leCap, w, h, pit.seedX, pit.seedY);
  std::vector<std::uint8_t> valleyFloor(n, 0);
  std::vector<std::uint8_t> strictVal(n, 0);
  std::vector<std::pair<std::int32_t, std::int32_t>> qv;
  qv.reserve(1024);
  seedMicroPitMasks(h8, zeroM, basin, w, h, pit.spillCap, valleyFloor, strictVal, qv);
  const std::size_t sIdx = idx2d(pit.seedX, pit.seedY, w);
  if (valleyFloor[sIdx] == 0) {
    valleyFloor[sIdx] = 1;
    qv.emplace_back(pit.seedY, pit.seedX);
  }
  expandMicroPitFloor(h8, strictVal, w, h, valleyFloor, qv);
  assignMicroPitLabels(zeroM, vm, valleyFloor, bgO, hasAa, lab);
  if (trace != nullptr) {
    recordInteriorTrace(*trace, lab, h8, w, h, pit.seedX, pit.seedY);
  }
  return lab;
}

std::vector<std::uint8_t> computeValleyMask(std::span<const std::uint8_t> h8, std::int32_t width,
                                            std::int32_t height) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  std::vector<std::uint8_t> valMask(n, 0);
  if (width >= 5) {
    detectValleysX(h8, width, height, valMask);
  }
  if (height >= 5) {
    detectValleysY(h8, width, height, valMask);
  }
  rejectPerpendicularSaddles(h8, width, height, valMask);
  return valMask;
}

OpenUIResult discoverOpenUIWithList(std::span<const std::uint8_t> h8,
                                    std::span<const std::int8_t> lab0, std::int32_t width,
                                    std::int32_t height, const JobContext* job) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  OpenUIResult res;
  res.uI.assign(n, 0);
  res.pixels.reserve(std::min<std::size_t>(n, 65536));
  seedOpenUIFrontier(h8, lab0, width, height, res.uI, res.pixels);
  std::uint32_t step = 0;
  std::size_t qHead = 0;
  const std::uint8_t* hPtr = h8.data();
  const std::int8_t* lPtr = lab0.data();
  std::uint8_t* uPtr = res.uI.data();
  while (qHead < res.pixels.size()) {
    if (job != nullptr && (++step & 1023U) == 0U && job->cancelled()) {
      return res;
    }
    const auto [y, x] = res.pixels[qHead++];
    for (const CardinalBackDir& de : kCardinalBackDirs) {
      const std::int32_t ny = y + de.dy;
      const std::int32_t nx = x + de.dx;
      if (ny < 0 || ny >= height || nx < 0 || nx >= width) {
        continue;
      }
      const std::size_t ni = idx2d(nx, ny, width);
      if (hPtr[ni] < 255 && lPtr[ni] == 0 && uPtr[ni] == 0) {
        uPtr[ni] = 1;
        res.pixels.emplace_back(ny, nx);
      }
    }
  }
  return res;
}

std::vector<std::uint8_t> discoverOpenUI(std::span<const std::uint8_t> h8,
                                         std::span<const std::int8_t> lab0, std::int32_t width,
                                         std::int32_t height, const JobContext* job) {
  return discoverOpenUIWithList(h8, lab0, width, height, job).uI;
}

std::vector<std::int8_t> orderedFloodWithUI(
    std::span<const std::uint8_t> h8, std::span<const std::int8_t> lab0,
    std::span<const std::uint8_t> uI,
    std::span<const std::pair<std::int32_t, std::int32_t>> uIList, std::int32_t width,
    std::int32_t height, SmartFillTrace* trace, const JobContext* job) {
  if (trace != nullptr) {
    if (trace->bfsDist.size() !=
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
      trace->width = width;
      trace->height = height;
      const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
      trace->bfsDist.assign(n, SmartFillTrace::kUnreached);
      trace->parentDir.assign(n, static_cast<std::uint8_t>(FloodParentDir::None));
      trace->waveLevel.assign(n, 0);
    }
    return runOrderedFloodWithUIImpl<true>(h8, lab0, uI, uIList, width, height, trace, job);
  }
  return runOrderedFloodWithUIImpl<false>(h8, lab0, uI, uIList, width, height, nullptr, job);
}

std::vector<std::int8_t> orderedFlood(std::span<const std::uint8_t> h8,
                                      std::span<const std::int8_t> lab0, std::int32_t width,
                                      std::int32_t height, SmartFillTrace* trace,
                                      const JobContext* job) {
  const OpenUIResult res = discoverOpenUIWithList(h8, lab0, width, height, job);
  return orderedFloodWithUI(h8, lab0, res.uI, res.pixels, width, height, trace, job);
}

void clearGapRegionsScratchPool() noexcept {
  std::lock_guard<std::mutex> lk(gapScratchPoolMutex());
  std::vector<GapRegionsScratch>().swap(gapScratchPoolStorage());
}

}  // namespace sf::fill::smart
