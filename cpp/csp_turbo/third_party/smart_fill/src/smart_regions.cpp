#include "smart_regions.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "smart_math.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

struct RegionSpan {
  std::int32_t y = 0;
  std::int32_t x0 = 0;
  std::int32_t x1 = 0;
  std::int32_t parentY = -1;
  std::int32_t parentLx = 0;
  std::int32_t parentRx = -1;
  bool fromZero = false;
};

struct FloodContext {
  std::span<const std::uint8_t> h8;
  std::span<const std::uint8_t> vm;
  std::int32_t w = 0;
  std::int32_t h = 0;
  bool hasAa = false;
  bool hasVm = false;
};

inline bool isAaSkirtPixel(std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                           std::int32_t x, std::int32_t y) noexcept {
  const std::size_t ci = idx2d(x, y, w);
  const std::int32_t hv = h8[ci];
  if (hv <= 0 || hv > 12) {
    return false;
  }
  const std::uint8_t* hPtr = h8.data();
  const std::int32_t m4 = std::max(
      std::max(y > 0 ? static_cast<std::int32_t>(hPtr[ci - static_cast<std::size_t>(w)]) : 0,
               y + 1 < h ? static_cast<std::int32_t>(hPtr[ci + static_cast<std::size_t>(w)]) : 0),
      std::max(x > 0 ? static_cast<std::int32_t>(hPtr[ci - 1]) : 0,
               x + 1 < w ? static_cast<std::int32_t>(hPtr[ci + 1]) : 0));
  return m4 >= std::max(hv * 4, 32);
}

bool validDiagVmStep(const FloodContext& ctx, std::int32_t x, std::int32_t y, std::int32_t dx,
                     std::int32_t dy, bool allowParallelWalls) noexcept {
  const std::int32_t nx = x + dx;
  const std::int32_t ny = y + dy;
  const std::int32_t w1 = ctx.h8[idx2d(nx, y, ctx.w)];
  const std::int32_t w2 = ctx.h8[idx2d(x, ny, ctx.w)];
  if (w1 <= 0 || w1 >= 255 || w2 <= 0 || w2 >= 255) {
    return false;
  }
  const std::int32_t yUp = y - dy;
  const std::int32_t yDn2 = y + (2 * dy);
  const std::int32_t xO1 = x + (2 * dx);
  const std::int32_t xO2 = x - dx;
  const std::int32_t ow1 = std::max(paddedH8(ctx.h8, ctx.w, ctx.h, nx, yUp, 0),
                                    paddedH8(ctx.h8, ctx.w, ctx.h, xO1, y, 0));
  const std::int32_t ow2 = std::max(paddedH8(ctx.h8, ctx.w, ctx.h, x, yDn2, 0),
                                    paddedH8(ctx.h8, ctx.w, ctx.h, xO2, ny, 0));
  if ((ow1 > w1 && ow2 > w2) || ((ow1 > w1 || ow2 > w2) && ow1 >= 96 && ow2 >= 96)) {
    return true;
  }
  // Fix 3C: Thin 1px 45-deg strokes already peak at w1,w2 >= 160 so outward drops below 96.
  if (allowParallelWalls && w1 >= 160 && w2 >= 160) {
    return true;
  }
  if (!allowParallelWalls || ow1 < 96 || ow2 < 96) {
    return false;
  }
  const bool pw1 = paddedH8(ctx.h8, ctx.w, ctx.h, x, yUp, 0) >= 136 &&
                   paddedH8(ctx.h8, ctx.w, ctx.h, xO1, ny, 0) >= 136;
  const bool pw2 = paddedH8(ctx.h8, ctx.w, ctx.h, xO2, y, 0) >= 136 &&
                   paddedH8(ctx.h8, ctx.w, ctx.h, nx, yDn2, 0) >= 136;
  return pw1 && pw2;
}

bool risesToWallOutward(const FloodContext& ctx, std::int32_t sx, std::int32_t sy,
                        std::int32_t rdx, std::int32_t rdy, std::int32_t startVal) noexcept {
  const std::int32_t target = std::max(std::max(startVal * 2, startVal + 32), 136);
  std::int32_t prev = startVal;
  std::int32_t peak = startVal;
  for (std::int32_t step = 1; step <= 5; ++step) {
    const std::int32_t x = sx + (step * rdx);
    const std::int32_t y = sy + (step * rdy);
    const std::int32_t v = paddedH8(ctx.h8, ctx.w, ctx.h, x, y, 0);
    if (v == 0) {
      return false;
    }
    if (v < prev - 24 && peak < target) {
      return false;
    }
    if (v > peak) {
      peak = v;
      if (peak >= target) {
        return true;
      }
    }
    prev = v;
  }
  return false;
}

bool validSoftAaFlankBridge(const FloodContext& ctx, std::int32_t x, std::int32_t y,
                            std::int32_t dx, std::int32_t dy) noexcept {
  const std::int32_t nx = x + dx;
  const std::int32_t ny = y + dy;
  const std::int32_t w1 = ctx.h8[idx2d(nx, y, ctx.w)];
  const std::int32_t w2 = ctx.h8[idx2d(x, ny, ctx.w)];
  if (w1 <= 0 || w1 > 64 || w2 <= 0 || w2 > 64) {
    return false;
  }
  // Destination (nx, ny) must remain flanked on BOTH forward cardinal sides by AA toes
  // (guarantees we are stepping deeper inside a converging V-corridor, NEVER into open exterior
  // across a single stroke or pressure dip).
  const std::int32_t fwd1 = paddedH8(ctx.h8, ctx.w, ctx.h, nx + dx, ny, 0);
  const std::int32_t fwd2 = paddedH8(ctx.h8, ctx.w, ctx.h, nx, ny + dy, 0);
  if (fwd1 <= 0 || fwd2 <= 0) {
    return false;
  }
  const bool wall1 = risesToWallOutward(ctx, nx, y, dx, 0, w1) ||
                     risesToWallOutward(ctx, nx, y, 0, -dy, w1);
  if (!wall1) {
    return false;
  }
  const bool wall2 = risesToWallOutward(ctx, x, ny, -dx, 0, w2) ||
                     risesToWallOutward(ctx, x, ny, 0, dy, w2);
  return wall2;
}

bool validMouthBridge(const FloodContext& ctx, std::int32_t x, std::int32_t y, std::int32_t dx,
                      std::int32_t dy) noexcept {
  const std::int32_t nx = x + dx;
  const std::int32_t ny = y + dy;
  const std::int32_t w1 = ctx.h8[idx2d(nx, y, ctx.w)];
  const std::int32_t w2 = ctx.h8[idx2d(x, ny, ctx.w)];
  if (w1 <= 0 || w1 > 48 || w2 <= 0 || w2 > 48) {
    return false;
  }
  const std::int32_t ow1 = std::max(paddedH8(ctx.h8, ctx.w, ctx.h, nx, y - dy, 0),
                                    paddedH8(ctx.h8, ctx.w, ctx.h, x + (2 * dx), y, 0));
  const std::int32_t ow2 = std::max(paddedH8(ctx.h8, ctx.w, ctx.h, x, y + (2 * dy), 0),
                                    paddedH8(ctx.h8, ctx.w, ctx.h, x - dx, ny, 0));
  return ow1 >= std::max(w1 * 3, 136) && ow2 >= std::max(w2 * 3, 136);
}

inline void pushVerticalFromZeroSpan(std::int32_t h, std::int32_t ny, std::int32_t lx,
                                     std::int32_t rx, std::int32_t curY, std::int32_t parentY,
                                     std::int32_t parentLx, std::int32_t parentRx,
                                     std::vector<RegionSpan>& stack) {
  if (ny < 0 || ny >= h) {
    return;
  }
  if (ny != parentY || parentRx < parentLx) {
    stack.push_back(RegionSpan{ny, lx, rx, curY, lx, rx, true});
    return;
  }
  if (lx < parentLx) {
    stack.push_back(RegionSpan{ny, lx, std::min(rx, parentLx - 1), curY, lx, rx, true});
  }
  if (rx > parentRx) {
    stack.push_back(RegionSpan{ny, std::max(lx, parentRx + 1), rx, curY, lx, rx, true});
  }
}

bool canStepDiagonalFromZero(const FloodContext& ctx, std::int32_t cx, std::int32_t y,
                             std::int32_t dx, std::int32_t dy, bool aIsVm,
                             std::span<const std::int8_t> lab) noexcept {
  const std::int32_t ny = y + dy;
  const std::int32_t nx = cx + dx;
  if (ny < 0 || ny >= ctx.h || nx < 0 || nx >= ctx.w) {
    return false;
  }
  const std::size_t ni = idx2d(nx, ny, ctx.w);
  if (lab[ni] != 0) {
    return false;
  }
  const bool nIsZero = ctx.h8[ni] == 0;
  if (ctx.hasAa && nIsZero && isAaSkirtPixel(ctx.h8, ctx.w, ctx.h, nx, y) &&
      isAaSkirtPixel(ctx.h8, ctx.w, ctx.h, cx, ny)) {
    return true;
  }
  const bool bIsVm = ctx.hasVm && ctx.vm[ni] != 0;
  if (ctx.hasAa && (nIsZero || (bIsVm && ctx.h8[ni] <= kShallowValBound)) &&
      validSoftAaFlankBridge(ctx, cx, y, dx, dy)) {
    return true;
  }
  if (!ctx.hasVm) {
    return false;
  }
  const bool vmDiag = aIsVm && bIsVm && ctx.h8[ni] <= kShallowValBound &&
                      validDiagVmStep(ctx, cx, y, dx, dy, false);
  const bool mouthBridge =
      (aIsVm || bIsVm) && nIsZero && validMouthBridge(ctx, cx, y, dx, dy);
  return vmDiag || mouthBridge;
}

void pushDiagonalFromZeroEndpoint(const FloodContext& ctx, std::int32_t cx, std::int32_t y,
                                  std::int32_t dx, std::span<const std::int8_t> lab,
                                  std::vector<RegionSpan>& stack) {
  const std::int32_t nx = cx + dx;
  if (nx < 0 || nx >= ctx.w || ctx.h8[idx2d(nx, y, ctx.w)] == 0) {
    return;
  }
  const bool aIsVm = ctx.hasVm && ctx.vm[idx2d(cx, y, ctx.w)] != 0;
  if (canStepDiagonalFromZero(ctx, cx, y, dx, -1, aIsVm, lab)) {
    stack.push_back(RegionSpan{y - 1, nx, nx, -1, 0, -1, false});
  }
  if (canStepDiagonalFromZero(ctx, cx, y, dx, 1, aIsVm, lab)) {
    stack.push_back(RegionSpan{y + 1, nx, nx, -1, 0, -1, false});
  }
}

void pushDiagonalsFromZeroSpan(const FloodContext& ctx, std::int32_t y, std::int32_t lx,
                               std::int32_t rx, std::span<const std::int8_t> lab,
                               std::vector<RegionSpan>& stack) {
  if (!ctx.hasVm && !ctx.hasAa) {
    return;
  }
  pushDiagonalFromZeroEndpoint(ctx, lx, y, -1, lab, stack);
  pushDiagonalFromZeroEndpoint(ctx, rx, y, 1, lab, stack);
}

bool valleyHeightCompatible(std::int32_t hv, std::int32_t nv) noexcept {
  // Fix 3C: Continuing inside an entered vm==1 channel (hv>0 && nv>0) allows half-pixel straddle
  // height jumps up to 80; entering from hv==0 still requires nv <= kShallowValBound (96).
  return std::abs(nv - hv) <= kValJumpBound ||
         (hv > 0 && nv > 0 && std::abs(nv - hv) <= 80) ||
         (hv <= kShallowValBound && nv <= kShallowValBound);
}

struct VmZeroExitGuard {
  std::span<const std::uint8_t> h8;
  std::int32_t w = 0;
  std::int32_t h = 0;
  bool enabled = false;
  std::vector<std::uint8_t> zeroState;  // 0=unseen, 1=approved tiny tip pocket, 2=rejected big/border
  std::vector<std::pair<std::int32_t, std::int32_t>> q;

  bool allowExitToZero(std::int32_t sx, std::int32_t sy) {
    if (!enabled) {
      return true;
    }
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t si = idx2d(sx, sy, w);
    if (zeroState.empty()) {
      zeroState.assign(n, 0);
      q.reserve(264);
    }
    if (zeroState[si] != 0) {
      return zeroState[si] == 1;
    }
    const std::uint8_t* hPtr = h8.data();
    q.clear();
    zeroState[si] = 3;
    q.emplace_back(sx, sy);
    std::int32_t minX = sx, maxX = sx, minY = sy, maxY = sy;
    bool ok = true;
    std::size_t qh = 0;
    while (qh < q.size() && ok) {
      const auto [px, py] = q[qh++];
      if (px == 0 || px + 1 == w || py == 0 || py + 1 == h) {
        ok = false;
      }
      if (px < minX) minX = px;
      if (px > maxX) maxX = px;
      if (py < minY) minY = py;
      if (py > maxY) maxY = py;
      if (!ok || q.size() > 256 || (maxX - minX) > 34 || (maxY - minY) > 34) {
        ok = false;
        break;
      }
      for (const CardinalBackDir& de : kCardinalBackDirs) {
        const std::int32_t nx = px + de.dx;
        const std::int32_t ny = py + de.dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (hPtr[ni] == 0) {
          if (zeroState[ni] == 2) {
            ok = false;
            break;
          }
          if (zeroState[ni] == 0) {
            zeroState[ni] = 3;
            q.emplace_back(nx, ny);
          }
        }
      }
    }
    const std::uint8_t mark =
        (ok && q.size() <= 256 && (maxX - minX) <= 34 && (maxY - minY) <= 34) ? 1 : 2;
    for (const auto& [px, py] : q) {
      zeroState[idx2d(px, py, w)] = mark;
    }
    return mark == 1;
  }
};

void expandSingleVmPixel(const FloodContext& ctx, std::int32_t x, std::int32_t y,
                         std::span<const std::int8_t> lab, std::vector<RegionSpan>& stack,
                         VmZeroExitGuard& zeroGuard) {
  const std::int32_t hv = ctx.h8[idx2d(x, y, ctx.w)];
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kCard = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
  for (const auto& [dy, dx] : kCard) {
    const std::int32_t ny = y + dy;
    const std::int32_t nx = x + dx;
    if (ny < 0 || ny >= ctx.h || nx < 0 || nx >= ctx.w) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, ctx.w);
    if ((ctx.h8[ni] == 0 || (ctx.hasVm && ctx.vm[ni] != 0)) && lab[ni] == 0 &&
        valleyHeightCompatible(hv, ctx.h8[ni])) {
      // Never let a dry-grain / soft-stroke vm channel (hv > 0) tunnel across a solid stroke
      // into a separate large (>256 px) or border-touching h8 == 0 exterior!
      if (hv > 0 && ctx.h8[ni] == 0 && !zeroGuard.allowExitToZero(nx, ny)) {
        continue;
      }
      stack.push_back(RegionSpan{ny, nx, nx, -1, 0, -1, false});
    }
  }
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDiags = {
      {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  for (const auto& [dy, dx] : kDiags) {
    const std::int32_t ny = y + dy;
    const std::int32_t nx = x + dx;
    if (ny < 0 || ny >= ctx.h || nx < 0 || nx >= ctx.w) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, ctx.w);
    if (ctx.hasVm && ctx.vm[ni] != 0 && lab[ni] == 0 && valleyHeightCompatible(hv, ctx.h8[ni]) &&
        validDiagVmStep(ctx, x, y, dx, dy, true)) {
      stack.push_back(RegionSpan{ny, nx, nx, -1, 0, -1, false});
    }
  }
}

std::int32_t floodZeroRunOnRow(const FloodContext& ctx, std::int32_t y, std::int32_t x,
                               const RegionSpan& sp, std::vector<std::int8_t>& lab,
                               std::vector<RegionSpan>& stack) {
  const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(ctx.w);
  const std::uint8_t* hRow = ctx.h8.data() + rowOff;
  std::int8_t* lRow = lab.data() + rowOff;

  std::int32_t lx = x;
  while (lx > 0 && hRow[lx - 1] == 0 && lRow[lx - 1] == 0) {
    --lx;
  }
  std::int32_t rx = x;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  while (rx + 32 < ctx.w) {
    const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hRow + rx + 1));
    const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lRow + rx + 1));
    const __m256i vOr = _mm256_or_si256(vH, vL);
    const std::uint32_t m =
        ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vOr, vZero)));
    if (m == 0U) {
      rx += 32;
    } else {
      rx += static_cast<std::int32_t>(std::countr_zero(m));
      break;
    }
  }
#endif
  while (rx + 1 < ctx.w && hRow[rx + 1] == 0 && lRow[rx + 1] == 0) {
    ++rx;
  }
  std::memset(lRow + lx, 1, static_cast<std::size_t>(rx - lx + 1));
  if (ctx.hasVm) {
    const std::uint8_t* vmRow = ctx.vm.data() + rowOff;
    if (lx > 0 && vmRow[lx - 1] != 0 && lRow[lx - 1] == 0 && hRow[lx - 1] <= kShallowValBound) {
      stack.push_back(RegionSpan{y, lx - 1, lx - 1, -1, 0, -1, false});
    }
    if (rx + 1 < ctx.w && vmRow[rx + 1] != 0 && lRow[rx + 1] == 0 &&
        hRow[rx + 1] <= kShallowValBound) {
      stack.push_back(RegionSpan{y, rx + 1, rx + 1, -1, 0, -1, false});
    }
  }
  pushVerticalFromZeroSpan(ctx.h, y - 1, lx, rx, y, sp.parentY, sp.parentLx, sp.parentRx, stack);
  pushVerticalFromZeroSpan(ctx.h, y + 1, lx, rx, y, sp.parentY, sp.parentLx, sp.parentRx, stack);
  pushDiagonalsFromZeroSpan(ctx, y, lx, rx, lab, stack);
  return rx + 1;
}

std::vector<std::int8_t> floodRegionsIntoLab(std::span<const std::uint8_t> h8,
                                             std::span<const std::uint8_t> vm, std::int32_t w,
                                             std::int32_t h, std::int32_t seedY, std::int32_t seedX,
                                             bool hasAa, const JobContext* job) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::int8_t> lab(n, 0);
  const bool hasVm = !vm.empty() && [&]() noexcept {
    const std::uint8_t* p = vm.data();
    std::size_t i = 0;
#if defined(__AVX2__)
    for (; i + 32 <= n; i += 32) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
      if (!_mm256_testz_si256(v, v)) return true;
    }
#endif
    for (; i < n; ++i) {
      if (p[i] != 0) return true;
    }
    return false;
  }();
  const std::size_t si = idx2d(seedX, seedY, w);
  if (h8[si] != 0 && (!hasVm || vm[si] == 0)) {
    return lab;
  }
  const FloodContext ctx{.h8 = h8, .vm = vm, .w = w, .h = h, .hasAa = hasAa, .hasVm = hasVm};
  VmZeroExitGuard zeroGuard{.h8 = h8, .w = w, .h = h, .enabled = (h8[si] == 0)};
  std::vector<RegionSpan> stack;
  stack.reserve(4096);
  stack.push_back(RegionSpan{seedY, seedX, seedX, -1, 0, -1, false});
  std::uint32_t step = 0;
  const std::uint8_t* hPtr = h8.data();
  const std::uint8_t* vmPtr = hasVm ? vm.data() : nullptr;
  while (!stack.empty()) {
    if (job != nullptr && (++step & 255U) == 0U && job->cancelled()) {
      return lab;
    }
    const RegionSpan sp = stack.back();
    stack.pop_back();
    const std::size_t rowOff = static_cast<std::size_t>(sp.y) * static_cast<std::size_t>(w);
    const std::uint8_t* hRow = hPtr + rowOff;
    std::int8_t* lRow = lab.data() + rowOff;
    std::int32_t x = sp.x0;
    while (x <= sp.x1) {
      if (lRow[x] != 0) {
        ++x;
        continue;
      }
      if (hRow[x] == 0) {
        x = floodZeroRunOnRow(ctx, sp.y, x, sp, lab, stack);
      } else if (hasVm && vmPtr[rowOff + static_cast<std::size_t>(x)] != 0 &&
                 (!sp.fromZero || hRow[x] <= kShallowValBound)) {
        lRow[x] = 1;
        expandSingleVmPixel(ctx, x, sp.y, lab, stack, zeroGuard);
        ++x;
      } else {
        ++x;
      }
    }
  }
  return lab;
}

std::int32_t fillMaskSpanRun(std::span<const std::uint8_t> mask, std::int32_t w, std::int32_t h,
                             std::int32_t y, std::int32_t x, const RegionSpan& sp,
                             std::vector<std::uint8_t>& out, std::vector<RegionSpan>& stack) {
  const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
  const std::uint8_t* mRow = mask.data() + rowOff;
  std::uint8_t* oRow = out.data() + rowOff;
  std::int32_t lx = x;
  while (lx > 0 && mRow[lx - 1] != 0 && oRow[lx - 1] == 0) {
    --lx;
  }
  std::int32_t rx = x;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  while (rx + 32 < w) {
    const __m256i vM = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(mRow + rx + 1));
    const __m256i vO = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(oRow + rx + 1));
    const __m256i vBad = _mm256_or_si256(_mm256_cmpeq_epi8(vM, vZero),
                                         _mm256_andnot_si256(_mm256_cmpeq_epi8(vO, vZero),
                                                             _mm256_set1_epi8(-1)));
    const std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(vBad));
    if (m == 0U) {
      rx += 32;
    } else {
      rx += static_cast<std::int32_t>(std::countr_zero(m));
      break;
    }
  }
#endif
  while (rx + 1 < w && mRow[rx + 1] != 0 && oRow[rx + 1] == 0) {
    ++rx;
  }
  std::memset(oRow + lx, 1, static_cast<std::size_t>(rx - lx + 1));
  pushVerticalFromZeroSpan(h, y - 1, lx, rx, y, sp.parentY, sp.parentLx, sp.parentRx, stack);
  pushVerticalFromZeroSpan(h, y + 1, lx, rx, y, sp.parentY, sp.parentLx, sp.parentRx, stack);
  return rx + 1;
}

void scanMaskSpanRow(std::span<const std::uint8_t> mask, std::int32_t w, std::int32_t h,
                     const RegionSpan& sp, std::vector<std::uint8_t>& out,
                     std::vector<RegionSpan>& stack) {
  const std::size_t rowOff = static_cast<std::size_t>(sp.y) * static_cast<std::size_t>(w);
  const std::uint8_t* mRow = mask.data() + rowOff;
  const std::uint8_t* oRow = out.data() + rowOff;
  std::int32_t x = sp.x0;
  while (x <= sp.x1) {
    if (mRow[x] == 0 || oRow[x] != 0) {
      ++x;
    } else {
      x = fillMaskSpanRun(mask, w, h, sp.y, x, sp, out, stack);
    }
  }
}

void finalizeLabelsInPlace(std::vector<std::int8_t>& lab, std::span<const std::uint8_t> h8,
                           std::span<const std::uint8_t> vm, std::span<const std::uint8_t> bgO,
                           bool hasAa, bool seedWasZero) noexcept {
  const std::size_t n = lab.size();
  std::int8_t* lPtr = lab.data();
  const std::uint8_t* hPtr = h8.data();
  if (bgO.empty() && (seedWasZero || !hasAa)) {
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i vZero = _mm256_setzero_si256();
    const __m256i vTwo = _mm256_set1_epi8(2);
    for (; i + 32 <= n; i += 32) {
      const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lPtr + i));
      const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hPtr + i));
      const __m256i vBoth0 = _mm256_cmpeq_epi8(_mm256_or_si256(vL, vH), vZero);
      const __m256i vRes = _mm256_or_si256(vL, _mm256_and_si256(vBoth0, vTwo));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(lPtr + i), vRes);
    }
#endif
    for (; i < n; ++i) {
      if (lPtr[i] == 0 && hPtr[i] == 0) {
        lPtr[i] = 2;
      }
    }
    return;
  }
  const bool markVmO = hasAa && !seedWasZero && !vm.empty();
  const std::uint8_t* vmPtr = vm.data();
  const bool hasBg = !bgO.empty();
  const std::uint8_t* bgPtr = hasBg ? bgO.data() : nullptr;
  for (std::size_t i = 0; i < n; ++i) {
    if (lPtr[i] != 0) {
      continue;
    }
    if (hPtr[i] == 0 || (markVmO && vmPtr[i] != 0 && hPtr[i] < 128) || (hasBg && bgPtr[i] != 0)) {
      lPtr[i] = 2;
    }
  }
}

struct FringeAxis {
  std::int32_t isDiag;
  std::int32_t dy;
  std::int32_t dx;
};

struct FringeAxisCandidate {
  std::tuple<std::int32_t, std::int32_t, std::int32_t> score;
  std::int32_t targetY = 0;
  std::int32_t targetX = 0;
};

std::optional<FringeAxisCandidate> evaluateFringeAxis(std::span<const std::uint8_t> h8,
                                                      std::int32_t width, std::int32_t height,
                                                      std::int32_t sy, std::int32_t sx,
                                                      std::int32_t sVal, FringeAxis a) noexcept {
  const std::int32_t y1 = sy + a.dy;
  const std::int32_t x1 = sx + a.dx;
  const std::int32_t y2 = sy - a.dy;
  const std::int32_t x2 = sx - a.dx;
  if (y1 < 0 || y1 >= height || x1 < 0 || x1 >= width || y2 < 0 || y2 >= height || x2 < 0 ||
      x2 >= width) {
    return std::nullopt;
  }
  const std::int32_t v1 = h8[idx2d(x1, y1, width)];
  const std::int32_t v2 = h8[idx2d(x2, y2, width)];
  if (v1 == v2) {
    return std::nullopt;
  }
  const bool firstLower = v1 < v2;
  const std::int32_t vDn = firstLower ? v1 : v2;
  const std::int32_t vUp = firstLower ? v2 : v1;
  const std::int32_t diff = vUp - vDn;
  const bool strictMono = (vDn < sVal && sVal < vUp) && diff >= 24;
  const bool asymInner = a.isDiag == 0 && sVal <= 200 && vDn <= 32 && vUp >= 96 && diff >= 64;
  const bool softLow = sVal < 128 && (vDn < sVal && sVal < vUp) && diff >= 8;
  if (!strictMono && !asymInner && !softLow) {
    return std::nullopt;
  }
  return FringeAxisCandidate{
      .score = {(strictMono || asymInner) ? 1 : 0, diff, -a.isDiag},
      .targetY = firstLower ? y1 : y2,
      .targetX = firstLower ? x1 : x2,
  };
}

std::optional<std::pair<std::int32_t, std::int32_t>> findBestFringeAxisStep(
    std::span<const std::uint8_t> h8, std::int32_t width, std::int32_t height, std::int32_t sy,
    std::int32_t sx) noexcept {
  const std::int32_t sVal = h8[idx2d(sx, sy, width)];
  constexpr std::array<FringeAxis, 4> kAxes = {{{0, -1, 0}, {0, 0, -1}, {1, -1, -1}, {1, -1, 1}}};
  bool hasBest = false;
  FringeAxisCandidate best{};
  for (const FringeAxis& a : kAxes) {
    const auto cand = evaluateFringeAxis(h8, width, height, sy, sx, sVal, a);
    if (cand.has_value() && (!hasBest || cand->score > best.score)) {
      hasBest = true;
      best = *cand;
    }
  }
  return hasBest
             ? std::optional<std::pair<std::int32_t, std::int32_t>>({best.targetY, best.targetX})
             : std::nullopt;
}

bool stepDownhill8(std::span<const std::uint8_t> h8, std::int32_t width, std::int32_t height,
                   std::int32_t& cy, std::int32_t& cx) noexcept {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> kNbrs = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
  std::int32_t nxtV = h8[idx2d(cx, cy, width)];
  bool moved = false;
  std::int32_t nxtY = cy;
  std::int32_t nxtX = cx;
  for (const auto& [dy, dx] : kNbrs) {
    const std::int32_t ny = cy + dy;
    const std::int32_t nx = cx + dx;
    if (ny < 0 || ny >= height || nx < 0 || nx >= width) {
      continue;
    }
    const std::int32_t nv = h8[idx2d(nx, ny, width)];
    if (nv < nxtV) {
      nxtV = nv;
      nxtY = ny;
      nxtX = nx;
      moved = true;
    }
  }
  cy = nxtY;
  cx = nxtX;
  return moved;
}

std::optional<std::pair<std::int32_t, std::int32_t>> findBestNeighborValley(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> vm, std::int32_t width,
    std::int32_t height, std::int32_t sy, std::int32_t sx, std::int32_t sVal) noexcept {
  constexpr std::array<std::pair<std::int32_t, std::int32_t>, 4> kDirs = {
      {{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
  bool found = false;
  std::int32_t bestY = 0;
  std::int32_t bestX = 0;
  std::int32_t bestVal = 256;
  for (const auto& [dy, dx] : kDirs) {
    const std::int32_t ny = sy + dy;
    const std::int32_t nx = sx + dx;
    if (ny < 0 || ny >= height || nx < 0 || nx >= width) {
      continue;
    }
    const std::size_t ni = idx2d(nx, ny, width);
    const std::int32_t nv = h8[ni];
    if (vm[ni] != 0 && nv <= sVal - 40 && (!found || nv < bestVal)) {
      found = true;
      bestVal = nv;
      bestY = ny;
      bestX = nx;
    }
  }
  return found ? std::optional<std::pair<std::int32_t, std::int32_t>>({bestY, bestX})
               : std::nullopt;
}

bool detectHasAa(std::span<const std::uint8_t> h8) noexcept {
  const std::size_t n = h8.size();
  const std::uint8_t* p = h8.data();
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  const __m256i v255 = _mm256_set1_epi8(static_cast<char>(0xFF));
  for (; i + 32 <= n; i += 32) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    const __m256i isExt = _mm256_or_si256(_mm256_cmpeq_epi8(v, vZero), _mm256_cmpeq_epi8(v, v255));
    if (_mm256_movemask_epi8(isExt) != -1) {
      return true;
    }
  }
#endif
  for (; i < n; ++i) {
    if (p[i] > 0 && p[i] < 255) {
      return true;
    }
  }
  return false;
}

std::vector<std::uint8_t> buildZeroMask(std::span<const std::uint8_t> h8) {
  const std::size_t n = h8.size();
  std::vector<std::uint8_t> zeroM(n);
  const std::uint8_t* p = h8.data();
  std::uint8_t* z = zeroM.data();
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  const __m256i vOne = _mm256_set1_epi8(1);
  for (; i + 32 <= n; i += 32) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(z + i),
                        _mm256_and_si256(_mm256_cmpeq_epi8(v, vZero), vOne));
  }
#endif
  for (; i < n; ++i) {
    z[i] = p[i] == 0 ? 1 : 0;
  }
  return zeroM;
}

std::vector<std::int8_t> finishRegionsFromSeed(std::span<const std::uint8_t> h8,
                                               std::span<const std::uint8_t> vm,
                                               std::span<const std::uint8_t> bgO, std::int32_t w,
                                               std::int32_t h, std::int32_t fy, std::int32_t fx,
                                               bool hasAa, SmartFillTrace* trace,
                                               const JobContext* job) {
  std::vector<std::int8_t> lab = floodRegionsIntoLab(h8, vm, w, h, fy, fx, hasAa, job);
  if (job != nullptr && job->cancelled()) {
    return lab;
  }
  const bool seedWasZero = h8[idx2d(fx, fy, w)] == 0;
  if (hasAa && seedWasZero) {
    rescueTrappedZeroSpecks(lab, h8, vm, bgO, {}, w, h, hasAa);
  }
  finalizeLabelsInPlace(lab, h8, vm, bgO, hasAa, seedWasZero);
  if (trace != nullptr) {
    recordInteriorTrace(*trace, lab, h8, w, h, fx, fy);
  }
  return lab;
}

}  // namespace

bool canStepRegionPixel(std::span<const std::uint8_t> h8, std::span<const std::uint8_t> vm,
                        std::int32_t w, std::int32_t h, bool hasAa, bool hasVm, std::int32_t x,
                        std::int32_t y, std::int32_t dx, std::int32_t dy) noexcept {
  const std::int32_t nx = x + dx;
  const std::int32_t ny = y + dy;
  if (nx < 0 || nx >= w || ny < 0 || ny >= h) {
    return false;
  }
  const std::size_t ci = idx2d(x, y, w);
  const std::size_t ni = idx2d(nx, ny, w);
  const std::int32_t hv = h8[ci];
  const std::int32_t nv = h8[ni];
  const bool aZero = (hv == 0);
  const bool bZero = (nv == 0);
  const bool aVm = hasVm && !vm.empty() && vm[ci] != 0;
  const bool bVm = hasVm && !vm.empty() && vm[ni] != 0;
  if ((!aZero && !aVm) || (!bZero && !bVm)) {
    return false;
  }
  const FloodContext ctx{.h8 = h8, .vm = vm, .w = w, .h = h, .hasAa = hasAa, .hasVm = hasVm};
  if (dx == 0 || dy == 0) {
    // Cardinal step
    if (aZero) {
      if (bZero) return true;
      return bVm && nv <= kShallowValBound;
    }
    // From vm pixel
    return valleyHeightCompatible(hv, nv);
  }
  // Diagonal step
  if (aZero) {
    if (hasAa && bZero && isAaSkirtPixel(h8, w, h, nx, y) && isAaSkirtPixel(h8, w, h, x, ny)) {
      return true;
    }
    if (hasAa && (bZero || (bVm && nv <= kShallowValBound)) &&
        validSoftAaFlankBridge(ctx, x, y, dx, dy)) {
      return true;
    }
    if (!hasVm) {
      return false;
    }
    const bool vmDiag =
        aVm && bVm && nv <= kShallowValBound && validDiagVmStep(ctx, x, y, dx, dy, false);
    const bool mouthBridge = (aVm || bVm) && bZero && validMouthBridge(ctx, x, y, dx, dy);
    return vmDiag || mouthBridge;
  }
  // Diagonal from vm pixel (hv > 0)
  if (bZero && validMouthBridge(ctx, x, y, dx, dy)) {
    return true;
  }
  return bVm && valleyHeightCompatible(hv, nv) && validDiagVmStep(ctx, x, y, dx, dy, true);
}

bool hasLocalPeakAtLeast(const std::uint8_t* hPtr, std::int32_t w, std::int32_t h,
                         std::int32_t cx, std::int32_t cy, std::int32_t radius,
                         std::uint8_t thresh) noexcept {
  // Fast 3x3 check first (resolves >90% of crisp AA borders in a few reads)
  const std::int32_t y0f = std::max<std::int32_t>(0, cy - 1);
  const std::int32_t y1f = std::min<std::int32_t>(h - 1, cy + 1);
  const std::int32_t x0f = std::max<std::int32_t>(0, cx - 1);
  const std::int32_t x1f = std::min<std::int32_t>(w - 1, cx + 1);
  for (std::int32_t y = y0f; y <= y1f; ++y) {
    const std::uint8_t* row = hPtr + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    for (std::int32_t x = x0f; x <= x1f; ++x) {
      if (row[x] >= thresh) return true;
    }
  }
  // Exact D4-symmetric Chebyshev square [cx - radius .. cx + radius] x [cy - radius .. cy + radius]
  const std::int32_t y0 = std::max<std::int32_t>(0, cy - radius);
  const std::int32_t y1 = std::min<std::int32_t>(h - 1, cy + radius);
  const std::int32_t x0 = std::max<std::int32_t>(0, cx - radius);
  const std::int32_t x1 = std::min<std::int32_t>(w - 1, cx + radius);
  for (std::int32_t y = y0; y <= y1; ++y) {
    const std::uint8_t* row = hPtr + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    for (std::int32_t x = x0; x <= x1; ++x) {
      if (row[x] >= thresh) return true;
    }
  }
  return false;
}

struct SpeckRescueTier {
  std::int32_t maxHazeDist;
  std::uint8_t baseHazeH8;   // Always traversable faint haze (no peak check needed)
  std::uint8_t texHazeH8;    // Textured-brush fringe haze (requires adjacent strong stroke peak)
  std::uint8_t minPeakH8;    // Minimum local stroke core opacity for textured haze
  std::int32_t peakRadius;   // Symmetric Chebyshev radius for local stroke peak
  std::size_t maxTinyArea;
  std::int32_t maxTinySpan;
  std::int32_t maxIsoDist;
  std::uint8_t baseIsoH8;
  std::uint8_t texIsoH8;
  std::size_t maxIsoZeroArea;   // Unreached tiny h8==0 speck size allowed during Step 3 iso scan
  std::int32_t maxIsoZeroSpan;  // (prevents domino rejection against a distant tiny grain speck)
};

// Bounded, D4-symmetric, tile-invariant (total read reach <= kBoxMargin = 94 px) pass that rescues
// isolated dry-grain / soft-fringe h8==0 pockets trapped near lab==1 so they do not become bogus
// lab0==2 watershed seeds inside translucent textured brush strokes.
void runZeroSpeckRescuePass(std::vector<std::int8_t>& lab, std::span<const std::uint8_t> h8,
                            std::span<const std::uint8_t> vm, std::span<const std::uint8_t> bgO,
                            std::span<const std::uint8_t> outsideZone, std::int32_t w,
                            std::int32_t h, bool hasAa, const SpeckRescueTier& tier,
                            std::vector<std::pair<std::int32_t, std::int32_t>>& rescuedOut) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  const std::int8_t* lPtr = lab.data();
  const std::uint8_t* hPtr = h8.data();
  const bool hasVm = !vm.empty();
  const std::uint8_t* vmPtr = hasVm ? vm.data() : nullptr;
  const std::uint8_t* bgPtr = bgO.empty() ? nullptr : bgO.data();
  const std::uint8_t* ozPtr = outsideZone.empty() ? nullptr : outsideZone.data();

  auto minPeakForH8 = [&](std::int32_t hv) noexcept -> std::int32_t {
    // Low fringe dust (<= 48) only needs a moderate adjacent stroke (>= 96); deeper textured
    // haze (49..96) requires tier.minPeakH8 (>= 160) so pale lines are never crossed.
    const std::int32_t floorPk = (hv <= 48) ? 96 : static_cast<std::int32_t>(tier.minPeakH8);
    return std::max<std::int32_t>(floorPk, (hv * 5 + 1) / 2);
  };

  auto isStep1Haze = [&](std::int32_t x, std::int32_t y, std::uint8_t hv) noexcept -> bool {
    if (hv == 0 || hv > tier.texHazeH8) return false;
    if (hv <= tier.baseHazeH8) return true;
    const std::int32_t req = minPeakForH8(static_cast<std::int32_t>(hv));
    if (req > 255) return false;
    return hasLocalPeakAtLeast(hPtr, w, h, x, y, tier.peakRadius,
                               static_cast<std::uint8_t>(req));
  };

  auto isStep3IsoHaze = [&](std::int32_t x, std::int32_t y, std::uint8_t hv) noexcept -> bool {
    if (hv > tier.texIsoH8) return false;
    if (hv <= tier.baseIsoH8) return true;
    const std::int32_t adj = std::max<std::int32_t>(
        0, static_cast<std::int32_t>(hv) -
               static_cast<std::int32_t>(tier.texIsoH8 - tier.texHazeH8));
    const std::int32_t req = minPeakForH8(adj);
    if (req > 255) return false;
    return hasLocalPeakAtLeast(hPtr, w, h, x, y, tier.peakRadius,
                               static_cast<std::uint8_t>(req));
  };

  // Step 1: Collect 4-boundary pixels of lab == 1 that touch eligible haze
  struct BfsNode {
    std::int32_t x;
    std::int32_t y;
    std::int8_t d;
  };
  std::vector<BfsNode> q;
  // seenHaze: 0 = unvisited, 1 = queued/visited, 2 = checked & rejected (avoids repeat peak scans)
  std::vector<std::uint8_t> seenHaze;

  auto trySeedHaze = [&](std::int32_t nx, std::int32_t ny) {
    const std::size_t ni = idx2d(nx, ny, w);
    const std::uint8_t hv = hPtr[ni];
    if (lPtr[ni] != 0 || hv == 0 || hv > tier.texHazeH8) return;
    if (bgPtr != nullptr && bgPtr[ni] != 0) return;
    if (ozPtr != nullptr && ozPtr[ni] != 0) return;
    if (!seenHaze.empty() && seenHaze[ni] != 0) return;
    if (!isStep1Haze(nx, ny, hv)) {
      if (!seenHaze.empty()) seenHaze[ni] = 2;
      return;
    }
    if (seenHaze.empty()) {
      seenHaze.assign(n, 0);
      q.reserve(4096);
    }
    seenHaze[ni] = 1;
    q.push_back(BfsNode{nx, ny, 1});
  };

  for (std::int32_t y = 0; y < h; ++y) {
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
    const std::int8_t* lRow = lPtr + rowOff;
    std::int32_t x = 0;
#if defined(__AVX2__)
    const __m256i vOne = _mm256_set1_epi8(1);
    for (; x + 32 <= w; x += 32) {
      const __m256i vL = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lRow + x));
      std::uint32_t m = static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vL, vOne)));
      if (m == 0U) continue;
      // Fast skip interior all-1 runs if rows above/below are also all-1
      if (m == 0xFFFFFFFFU && y > 0 && y + 1 < h && x > 0 && x + 32 < w) {
        const __m256i vUp = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lRow - w + x));
        const __m256i vDn = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lRow + w + x));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_and_si256(vUp, vDn), vOne)) == -1 &&
            lRow[x - 1] == 1 && lRow[x + 32] == 1) {
          continue;
        }
      }
      while (m != 0U) {
        const std::int32_t cx = x + static_cast<std::int32_t>(std::countr_zero(m));
        if (y > 0) trySeedHaze(cx, y - 1);
        if (y + 1 < h) trySeedHaze(cx, y + 1);
        if (cx > 0) trySeedHaze(cx - 1, y);
        if (cx + 1 < w) trySeedHaze(cx + 1, y);
        m &= m - 1U;
      }
    }
#endif
    for (; x < w; ++x) {
      if (lRow[x] != 1) continue;
      if (y > 0) trySeedHaze(x, y - 1);
      if (y + 1 < h) trySeedHaze(x, y + 1);
      if (x > 0) trySeedHaze(x - 1, y);
      if (x + 1 < w) trySeedHaze(x + 1, y);
    }
  }
  if (q.empty()) {
    return;
  }

  // Step 1 + Step 2: Bounded BFS from lab==1 through eligible haze AND through chained valid tiny
  // trapped h8==0 specks, counting every step pixel-by-pixel against maxHazeDist so total reach
  // stays strictly <= kBoxMargin (94 px) for exact 0-byte tile invariance.
  std::vector<std::uint8_t> compState;  // 0=unvisited, 1=valid tiny, 2=rejected big/border
  std::vector<std::uint8_t> candTiny;
  std::vector<std::vector<std::pair<std::int32_t, std::int32_t>>> tinyComps;
  std::vector<std::pair<std::int32_t, std::int32_t>> cQueue;

  auto classifyZeroComp = [&](std::int32_t hx, std::int32_t hy) -> std::uint8_t {
    const std::size_t hi = idx2d(hx, hy, w);
    if (compState.empty()) {
      compState.assign(n, 0);
      candTiny.assign(n, 0);
      cQueue.reserve(tier.maxTinyArea + 8);
    }
    if (compState[hi] != 0) {
      return compState[hi];
    }
    cQueue.clear();
    compState[hi] = 3;  // in-progress
    cQueue.emplace_back(hx, hy);
    std::int32_t minX = hx, maxX = hx, minY = hy, maxY = hy;
    bool valid = true;
    std::size_t ch = 0;
    while (ch < cQueue.size() && valid) {
      const auto [cx, cy] = cQueue[ch++];
      const std::size_t ci = idx2d(cx, cy, w);
      if (cx == 0 || cx + 1 == w || cy == 0 || cy + 1 == h) valid = false;
      if (bgPtr != nullptr && bgPtr[ci] != 0) valid = false;
      if (ozPtr != nullptr && ozPtr[ci] != 0) valid = false;
      if (cx < minX) minX = cx;
      if (cx > maxX) maxX = cx;
      if (cy < minY) minY = cy;
      if (cy > maxY) maxY = cy;
      if (!valid || cQueue.size() > tier.maxTinyArea || (maxX - minX) > tier.maxTinySpan ||
          (maxY - minY) > tier.maxTinySpan) {
        valid = false;
        break;  // No need to flood huge exterior components past maxTinyArea+1!
      }
      for (const CardinalBackDir& de : kCardinalBackDirs) {
        const std::int32_t nx = cx + de.dx;
        const std::int32_t ny = cy + de.dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (lPtr[ni] == 0 && hPtr[ni] == 0) {
          if (compState[ni] == 2) {
            // Touching an already-rejected prefix of the same big component -> reject symmetrically!
            valid = false;
            break;
          }
          if (compState[ni] == 0) {
            compState[ni] = 3;
            cQueue.emplace_back(nx, ny);
          }
        }
      }
    }
    if (valid && cQueue.size() <= tier.maxTinyArea && (maxX - minX) <= tier.maxTinySpan &&
        (maxY - minY) <= tier.maxTinySpan) {
      for (const auto& [px, py] : cQueue) {
        const std::size_t pi = idx2d(px, py, w);
        compState[pi] = 1;
        candTiny[pi] = 1;
      }
      tinyComps.push_back(cQueue);
      return 1;
    }
    // Mark the visited prefix as rejected (2) so any re-entry from another side also rejects
    for (const auto& [px, py] : cQueue) {
      compState[idx2d(px, py, w)] = 2;
    }
    return 2;
  };

  std::size_t qHead = 0;
  while (qHead < q.size()) {
    const BfsNode cur = q[qHead++];
    if (cur.d >= tier.maxHazeDist) continue;
    const std::int8_t nd = static_cast<std::int8_t>(cur.d + 1);
    for (const CardinalBackDir& de : kCardinalBackDirs) {
      const std::int32_t nx = cur.x + de.dx;
      const std::int32_t ny = cur.y + de.dy;
      if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
      const std::size_t ni = idx2d(nx, ny, w);
      if (seenHaze[ni] != 0 || lPtr[ni] != 0) continue;
      if (bgPtr != nullptr && bgPtr[ni] != 0) continue;
      if (ozPtr != nullptr && ozPtr[ni] != 0) continue;
      const std::uint8_t hv = hPtr[ni];
      if (hv == 0) {
        seenHaze[ni] = 1;
        if (classifyZeroComp(nx, ny) == 1 && nd < tier.maxHazeDist) {
          q.push_back(BfsNode{nx, ny, nd});
        }
      } else if (hv <= tier.texHazeH8 && isStep1Haze(nx, ny, hv)) {
        seenHaze[ni] = 1;
        if (nd < tier.maxHazeDist) {
          q.push_back(BfsNode{nx, ny, nd});
        }
      } else {
        seenHaze[ni] = 2;
      }
    }
  }
  if (tinyComps.empty()) {
    return;
  }

  // Step 3: Bounded fixed-point isolation verification (d <= maxIsoDist, lab != 1).
  // Rejects any candidate speck that can reach the border, bgO, outsideZone, lab==2, a previously
  // rejected speck, or any BIG/border-touching h8==0 exterior across eligible haze.
  // An unreached TINY dry-grain speck (area <= maxIsoZeroArea, span <= maxIsoZeroSpan, no border/bgO/oz)
  // just past maxHazeDist is classified lazily (compState=4) and walked through instead of causing
  // false domino rejection — if a real big exterior lies behind it within maxIsoDist, Step 3 still rejects!
  auto isSmallUnreachedZeroComp = [&](std::int32_t hx, std::int32_t hy) -> bool {
    const std::size_t hi = idx2d(hx, hy, w);
    if (compState[hi] == 4) return true;
    if (compState[hi] == 2) return false;
    cQueue.clear();
    compState[hi] = 3;
    cQueue.emplace_back(hx, hy);
    std::int32_t minX = hx, maxX = hx, minY = hy, maxY = hy;
    bool ok = true;
    std::size_t ch = 0;
    while (ch < cQueue.size() && ok) {
      const auto [cx, cy] = cQueue[ch++];
      const std::size_t ci = idx2d(cx, cy, w);
      if (cx == 0 || cx + 1 == w || cy == 0 || cy + 1 == h) ok = false;
      if (bgPtr != nullptr && bgPtr[ci] != 0) ok = false;
      if (ozPtr != nullptr && ozPtr[ci] != 0) ok = false;
      if (cx < minX) minX = cx;
      if (cx > maxX) maxX = cx;
      if (cy < minY) minY = cy;
      if (cy > maxY) maxY = cy;
      if (!ok || cQueue.size() > tier.maxIsoZeroArea || (maxX - minX) > tier.maxIsoZeroSpan ||
          (maxY - minY) > tier.maxIsoZeroSpan) {
        ok = false;
        break;
      }
      for (const CardinalBackDir& de : kCardinalBackDirs) {
        const std::int32_t nx = cx + de.dx;
        const std::int32_t ny = cy + de.dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (lPtr[ni] == 0 && hPtr[ni] == 0) {
          if (compState[ni] == 2) {
            ok = false;
            break;
          }
          if (compState[ni] == 0) {
            compState[ni] = 3;
            cQueue.emplace_back(nx, ny);
          }
        }
      }
    }
    const std::uint8_t mark =
        (ok && cQueue.size() <= tier.maxIsoZeroArea && (maxX - minX) <= tier.maxIsoZeroSpan &&
         (maxY - minY) <= tier.maxIsoZeroSpan)
            ? 4
            : 2;
    for (const auto& [px, py] : cQueue) {
      compState[idx2d(px, py, w)] = mark;
    }
    return mark == 4;
  };

  std::vector<std::uint8_t> alive(tinyComps.size(), 1);
  std::vector<std::uint32_t> isoStamp(n, 0);
  std::vector<std::uint8_t> isoHazeCache(n, 0);  // 0=unknown, 1=passable, 2=blocked
  std::uint32_t curStamp = 0;
  std::vector<BfsNode> isoQ;
  isoQ.reserve(2048);
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t ci = 0; ci < tinyComps.size(); ++ci) {
      if (alive[ci] == 0) continue;
      const auto& comp = tinyComps[ci];
      ++curStamp;
      isoQ.clear();
      bool isolated = true;
      for (const auto& [px, py] : comp) {
        const std::size_t pi = idx2d(px, py, w);
        isoStamp[pi] = curStamp;
        isoQ.push_back(BfsNode{px, py, 0});
      }
      std::size_t ih = 0;
      while (ih < isoQ.size() && isolated) {
        const BfsNode cur = isoQ[ih++];
        if (cur.d >= tier.maxIsoDist) continue;
        const std::int8_t nd = static_cast<std::int8_t>(cur.d + 1);
        for (const CardinalBackDir& de : kCardinalBackDirs) {
          const std::int32_t nx = cur.x + de.dx;
          const std::int32_t ny = cur.y + de.dy;
          if (nx < 0 || nx >= w || ny < 0 || ny >= h) {
            isolated = false;
            break;
          }
          const std::size_t ni = idx2d(nx, ny, w);
          if (lPtr[ni] == 1 || isoStamp[ni] == curStamp) continue;
          const std::uint8_t hv = hPtr[ni];
          if (hv > tier.texIsoH8) continue;
          if (hv > 0) {
            std::uint8_t hc = isoHazeCache[ni];
            if (hc == 0) {
              hc = isStep3IsoHaze(nx, ny, hv) ? 1 : 2;
              isoHazeCache[ni] = hc;
            }
            if (hc == 2) continue;
          }
          if (nx == 0 || nx + 1 == w || ny == 0 || ny + 1 == h || lPtr[ni] == 2 ||
              (bgPtr != nullptr && bgPtr[ni] != 0) || (ozPtr != nullptr && ozPtr[ni] != 0)) {
            isolated = false;
            break;
          }
          if (hv == 0 && candTiny[ni] == 0) {
            // Rejected candidate (compState==2) or big/border h8==0 exterior -> reject!
            // Tiny unreached dry-grain speck (compState==0/4) -> verify size and walk through.
            if (compState[ni] == 2 || !isSmallUnreachedZeroComp(nx, ny)) {
              isolated = false;
              break;
            }
          }
          isoStamp[ni] = curStamp;
          if (nd < tier.maxIsoDist) {
            isoQ.push_back(BfsNode{nx, ny, nd});
          }
        }
        // Also check Stage-2 region steps (8-connected AA-skirt / mouth / vm valley bridges) so
        // Step 3 isolation matches Step 4 traversal and never approves a speck that bridges outside!
        const std::size_t curIdx = idx2d(cur.x, cur.y, w);
        if (isolated && (hPtr[curIdx] == 0 || (hasVm && vmPtr[curIdx] != 0))) {
          constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> kStep8 = {
              {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
          for (const auto& [sdy, sdx] : kStep8) {
            const std::int32_t nx = cur.x + sdx;
            const std::int32_t ny = cur.y + sdy;
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            const std::size_t ni = idx2d(nx, ny, w);
            if (lPtr[ni] == 1 || isoStamp[ni] == curStamp) continue;
            const std::uint8_t hv = hPtr[ni];
            if (hv != 0 && (!hasVm || vmPtr[ni] == 0)) continue;
            if (!canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, cur.x, cur.y, sdx, sdy)) continue;
            if (nx == 0 || nx + 1 == w || ny == 0 || ny + 1 == h || lPtr[ni] == 2 ||
                (bgPtr != nullptr && bgPtr[ni] != 0) || (ozPtr != nullptr && ozPtr[ni] != 0)) {
              isolated = false;
              break;
            }
            if (hv == 0 && candTiny[ni] == 0) {
              if (compState[ni] == 2 || !isSmallUnreachedZeroComp(nx, ny)) {
                isolated = false;
                break;
              }
            }
            isoStamp[ni] = curStamp;
            if (nd < tier.maxIsoDist) {
              isoQ.push_back(BfsNode{nx, ny, nd});
            }
          }
        }
      }
      if (!isolated) {
        alive[ci] = 0;
        for (const auto& [px, py] : comp) {
          const std::size_t pi = idx2d(px, py, w);
          candTiny[pi] = 0;
          compState[pi] = 2;  // Mark rejected so neighbors also reject in fixed-point loop
        }
        changed = true;
      }
    }
  }
  for (std::size_t ci = 0; ci < tinyComps.size(); ++ci) {
    if (alive[ci] == 0) continue;
    for (const auto& [px, py] : tinyComps[ci]) {
      const std::size_t pi = idx2d(px, py, w);
      if (lab[pi] == 0) {
        lab[pi] = 1;
        rescuedOut.emplace_back(px, py);
      }
    }
  }
}

void rescueTrappedZeroSpecks(std::vector<std::int8_t>& lab, std::span<const std::uint8_t> h8,
                             std::span<const std::uint8_t> vm, std::span<const std::uint8_t> bgO,
                             std::span<const std::uint8_t> outsideZone, std::int32_t w,
                             std::int32_t h, bool hasAa) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  if (n == 0 || lab.size() != n || h8.size() != n) {
    return;
  }

  std::vector<std::pair<std::int32_t, std::int32_t>> rescued;

  // Tier 1: Outer wispy / feathery brush-fringe pockets (h8 <= 24 always, or 25..48 <= 40% of
  // adjacent stroke peak >= 96; area <= 256, span <= 34).
  // Max read reach from lab==1: 24 + 34 + 18 + 16 + 1 = 93 <= kBoxMargin (94 px).
  constexpr SpeckRescueTier kFringeTier{
      .maxHazeDist = 24,
      .baseHazeH8 = 24,
      .texHazeH8 = 48,
      .minPeakH8 = 96,
      .peakRadius = 10,
      .maxTinyArea = 256,
      .maxTinySpan = 34,
      .maxIsoDist = 18,
      .baseIsoH8 = 32,
      .texIsoH8 = 56,
      .maxIsoZeroArea = 64,
      .maxIsoZeroSpan = 16,
  };
  runZeroSpeckRescuePass(lab, h8, vm, bgO, outsideZone, w, h, hasAa, kFringeTier, rescued);

  // Tier 2: Tiny dry-grain micro-pores inside heavy textured strokes (25..48 <= 40% of peak >= 96,
  // or 49..96 <= 40% of heavy core >= 160; strictly tiny area <= 32, span <= 10 so real enclosed
  // eyes/rings never fill).
  // Max read reach from post-Tier-1 lab==1: 16 + 10 + 16 + 16 + 1 = 59 << kBoxMargin (94 px).
  constexpr SpeckRescueTier kMicroPoreTier{
      .maxHazeDist = 16,
      .baseHazeH8 = 24,
      .texHazeH8 = 96,
      .minPeakH8 = 160,
      .peakRadius = 10,
      .maxTinyArea = 32,
      .maxTinySpan = 10,
      .maxIsoDist = 16,
      .baseIsoH8 = 32,
      .texIsoH8 = 104,
      .maxIsoZeroArea = 32,
      .maxIsoZeroSpan = 12,
  };
  runZeroSpeckRescuePass(lab, h8, vm, bgO, outsideZone, w, h, hasAa, kMicroPoreTier, rescued);

  // Step 4: Resume Stage 2 valley/tip flooding from newly rescued interior specks so any
  // contiguous acute valley channel past a rescued pocket (e.g. textured/charcoal tips) fills cleanly,
  // while strictly refusing to breach into any border-touching or large (> 256 px) exterior zero pocket!
  if (!rescued.empty()) {
    const std::uint8_t* hPtr = h8.data();
    const std::uint8_t* bgPtr = bgO.empty() ? nullptr : bgO.data();
    const bool hasVm = !vm.empty();
    const std::uint8_t* ozPtr = outsideZone.empty() ? nullptr : outsideZone.data();
    std::vector<std::uint8_t> step4ZeroState;  // 0=unseen, 1=approved tiny, 2=rejected big/border
    std::vector<std::pair<std::int32_t, std::int32_t>> zq;
    auto isBoundedTipZeroComp = [&](std::int32_t sx, std::int32_t sy) -> bool {
      const std::size_t si = idx2d(sx, sy, w);
      if (step4ZeroState.empty()) {
        step4ZeroState.assign(n, 0);
        zq.reserve(264);
      }
      if (step4ZeroState[si] != 0) return step4ZeroState[si] == 1;
      zq.clear();
      step4ZeroState[si] = 3;
      zq.emplace_back(sx, sy);
      std::int32_t minX = sx, maxX = sx, minY = sy, maxY = sy;
      bool ok = true;
      std::size_t zh = 0;
      while (zh < zq.size() && ok) {
        const auto [px, py] = zq[zh++];
        const std::size_t pi = idx2d(px, py, w);
        if (px == 0 || px + 1 == w || py == 0 || py + 1 == h) ok = false;
        if (bgPtr != nullptr && bgPtr[pi] != 0) ok = false;
        if (ozPtr != nullptr && ozPtr[pi] != 0) ok = false;
        if (px < minX) minX = px;
        if (px > maxX) maxX = px;
        if (py < minY) minY = py;
        if (py > maxY) maxY = py;
        if (!ok || zq.size() > 256 || (maxX - minX) > 34 || (maxY - minY) > 34) {
          ok = false;
          break;
        }
        for (const CardinalBackDir& de : kCardinalBackDirs) {
          const std::int32_t nx = px + de.dx;
          const std::int32_t ny = py + de.dy;
          if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
          const std::size_t ni = idx2d(nx, ny, w);
          if (lab[ni] == 0 && hPtr[ni] == 0) {
            if (step4ZeroState[ni] == 2) {
              ok = false;
              break;
            }
            if (step4ZeroState[ni] == 0) {
              step4ZeroState[ni] = 3;
              zq.emplace_back(nx, ny);
            }
          }
        }
      }
      const std::uint8_t mark =
          (ok && zq.size() <= 256 && (maxX - minX) <= 34 && (maxY - minY) <= 34) ? 1 : 2;
      for (const auto& [px, py] : zq) {
        step4ZeroState[idx2d(px, py, w)] = mark;
      }
      return mark == 1;
    };
    constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> kNbr8 = {
        {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {-1, 1}, {1, -1}, {1, 1}}};
    std::size_t rh = 0;
    while (rh < rescued.size()) {
      const auto [cx, cy] = rescued[rh++];
      for (const auto& [dy, dx] : kNbr8) {
        const std::int32_t nx = cx + dx;
        const std::int32_t ny = cy + dy;
        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
        const std::size_t ni = idx2d(nx, ny, w);
        if (lab[ni] != 0) continue;
        if (bgPtr != nullptr && bgPtr[ni] != 0) continue;
        if (ozPtr != nullptr && ozPtr[ni] != 0) continue;
        if (hPtr[ni] != 0 && (!hasVm || vm[ni] == 0)) continue;
        if (!canStepRegionPixel(h8, vm, w, h, hasAa, hasVm, cx, cy, dx, dy)) continue;
        if (hPtr[ni] == 0 && !isBoundedTipZeroComp(nx, ny)) continue;
        lab[ni] = 1;
        rescued.emplace_back(nx, ny);
      }
    }
  }
}

std::vector<std::uint8_t> spanFloodMask(std::span<const std::uint8_t> mask, std::int32_t w,
                                        std::int32_t h, std::int32_t sx, std::int32_t sy) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::uint8_t> out(n, 0);
  if (sx < 0 || sx >= w || sy < 0 || sy >= h || mask[idx2d(sx, sy, w)] == 0) {
    return out;
  }
  std::vector<RegionSpan> stack;
  stack.reserve(4096);
  stack.push_back(RegionSpan{sy, sx, sx, -1, 0, -1, false});
  while (!stack.empty()) {
    const RegionSpan sp = stack.back();
    stack.pop_back();
    scanMaskSpanRow(mask, w, h, sp, out, stack);
  }
  return out;
}

void recordInteriorTrace(SmartFillTrace& trace, std::span<const std::int8_t> lab,
                         std::span<const std::uint8_t> h8, std::int32_t w, std::int32_t h,
                         std::int32_t sx, std::int32_t sy) {
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  trace.width = w;
  trace.height = h;
  trace.bfsDist.assign(n, SmartFillTrace::kUnreached);
  trace.parentDir.assign(n, static_cast<std::uint8_t>(FloodParentDir::None));
  trace.waveLevel.assign(n, 0);
  if (sx < 0 || sx >= w || sy < 0 || sy >= h) {
    return;
  }
  const std::size_t si = idx2d(sx, sy, w);
  if (lab[si] != 1) {
    return;
  }
  std::uint32_t* distPtr = trace.bfsDist.data();
  std::uint8_t* pdirPtr = trace.parentDir.data();
  std::uint8_t* wlvlPtr = trace.waveLevel.data();
  const std::int8_t* labPtr = lab.data();
  const std::uint8_t* h8Ptr = h8.data();

  // Build L2-resident 1-bit unvisited bitset of (lab == 1) so random BFS probes stay in L2!
  const std::size_t nWords = (n + 63U) >> 6;
  std::vector<std::uint64_t> unvis(nWords, 0);
  std::uint64_t* uBits = unvis.data();
  std::size_t totalLab1 = 0;
  {
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i vOne = _mm256_set1_epi8(1);
    for (; i + 64 <= n; i += 64) {
      const std::uint32_t lo = static_cast<std::uint32_t>(_mm256_movemask_epi8(
          _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(labPtr + i)), vOne)));
      const std::uint32_t hi = static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(labPtr + i + 32)), vOne)));
      const std::uint64_t mask = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
      uBits[i >> 6] = mask;
      totalLab1 += static_cast<std::size_t>(std::popcount(mask));
    }
#endif
    for (; i < n; ++i) {
      if (labPtr[i] == 1) {
        uBits[i >> 6] |= (std::uint64_t{1} << (i & 63U));
        ++totalLab1;
      }
    }
  }
  std::size_t visitedLab1 = 0;
  auto testAndClear = [&](std::uint32_t idx) noexcept -> bool {
    const std::size_t wi = idx >> 6;
    const std::uint64_t bit = std::uint64_t{1} << (idx & 63U);
    if ((uBits[wi] & bit) == 0U) {
      return false;
    }
    uBits[wi] &= ~bit;
    ++visitedLab1;
    return true;
  };

  uBits[si >> 6] &= ~(std::uint64_t{1} << (si & 63U));
  visitedLab1 = 1;
  distPtr[si] = 0;

  struct BfsNode {
    std::uint32_t ci;
    std::uint32_t x;
  };
  std::vector<BfsNode> curQ;
  std::vector<BfsNode> nextQ;
  const std::size_t estPerim =
      std::min<std::size_t>(n, static_cast<std::size_t>(w + h) * 4U + 4096U);
  curQ.reserve(estPerim);
  nextQ.reserve(estPerim);
  curQ.push_back(BfsNode{static_cast<std::uint32_t>(si), static_cast<std::uint32_t>(sx)});

  const std::uint32_t uw = static_cast<std::uint32_t>(w);
  const std::uint32_t uh = static_cast<std::uint32_t>(h);
  const std::uint32_t lastRowOff = (uh - 1u) * uw;
  constexpr std::uint8_t kDirFromUp = static_cast<std::uint8_t>(FloodParentDir::Down);
  constexpr std::uint8_t kDirFromDown = static_cast<std::uint8_t>(FloodParentDir::Up);
  constexpr std::uint8_t kDirFromLeft = static_cast<std::uint8_t>(FloodParentDir::Right);
  constexpr std::uint8_t kDirFromRight = static_cast<std::uint8_t>(FloodParentDir::Left);

  std::uint32_t dNext = 1u;
  while (!curQ.empty()) {
    nextQ.clear();
    for (const BfsNode node : curQ) {
      const std::uint32_t ci = node.ci;
      const std::uint32_t x = node.x;
      if (ci >= uw && ci < lastRowOff && x > 0u && x + 1u < uw) {
        const std::uint32_t u = ci - uw;
        if (testAndClear(u)) {
          distPtr[u] = dNext; pdirPtr[u] = kDirFromUp; nextQ.push_back(BfsNode{u, x});
        }
        const std::uint32_t d = ci + uw;
        if (testAndClear(d)) {
          distPtr[d] = dNext; pdirPtr[d] = kDirFromDown; nextQ.push_back(BfsNode{d, x});
        }
        const std::uint32_t l = ci - 1u;
        if (testAndClear(l)) {
          distPtr[l] = dNext; pdirPtr[l] = kDirFromLeft; nextQ.push_back(BfsNode{l, x - 1u});
        }
        const std::uint32_t r = ci + 1u;
        if (testAndClear(r)) {
          distPtr[r] = dNext; pdirPtr[r] = kDirFromRight; nextQ.push_back(BfsNode{r, x + 1u});
        }
      } else {
        if (ci >= uw) {
          const std::uint32_t u = ci - uw;
          if (testAndClear(u)) {
            distPtr[u] = dNext; pdirPtr[u] = kDirFromUp; nextQ.push_back(BfsNode{u, x});
          }
        }
        if (ci < lastRowOff) {
          const std::uint32_t d = ci + uw;
          if (testAndClear(d)) {
            distPtr[d] = dNext; pdirPtr[d] = kDirFromDown; nextQ.push_back(BfsNode{d, x});
          }
        }
        if (x > 0u) {
          const std::uint32_t l = ci - 1u;
          if (testAndClear(l)) {
            distPtr[l] = dNext; pdirPtr[l] = kDirFromLeft; nextQ.push_back(BfsNode{l, x - 1u});
          }
        }
        if (x + 1u < uw) {
          const std::uint32_t r = ci + 1u;
          if (testAndClear(r)) {
            distPtr[r] = dNext; pdirPtr[r] = kDirFromRight; nextQ.push_back(BfsNode{r, x + 1u});
          }
        }
      }
    }
    curQ.swap(nextQ);
    ++dNext;
  }

  // Pass 2 (0-cost when all lab==1 pixels were 4-connected): link any lab==1 tip islands reached
  // via Stage 2 diagonal AA-skirt / mouth / vm bridges or faint-haze speck rescue so orderedFlood
  // and the bottleneck/pinch detector never misclassify already-filled acute tips as unreached!
  constexpr std::uint32_t kUn = SmartFillTrace::kUnreached;
  if (visitedLab1 < totalLab1) {
    // 2a. Expand 8-connected across remaining lab==1 pixels (handles all diagonal bridges!)
    //     and bounded faint-haze (h8 <= 24) hops (handles rescueTrappedZeroSpecks islands).
    std::vector<std::uint32_t> q8;
    q8.reserve(std::min<std::size_t>(n, (totalLab1 - visitedLab1) * 4U + 256U));
    auto seedFromUnvisDiag = [&]() {
      for (std::size_t wi = 0; wi < nWords; ++wi) {
        std::uint64_t m = uBits[wi];
        while (m != 0ULL) {
          const std::uint32_t idx = static_cast<std::uint32_t>((wi << 6) + std::countr_zero(m));
          m &= m - 1ULL;
          const std::uint32_t cy = idx / uw;
          const std::uint32_t cx = idx - (cy * uw);
          std::uint32_t bestD = kUn;
          for (int dy = -1; dy <= 1; ++dy) {
            const std::int32_t ny = static_cast<std::int32_t>(cy) + dy;
            if (ny < 0 || ny >= h) continue;
            for (int dx = -1; dx <= 1; ++dx) {
              if (dx == 0 && dy == 0) continue;
              const std::int32_t nx = static_cast<std::int32_t>(cx) + dx;
              if (nx < 0 || nx >= w) continue;
              const std::uint32_t ni = static_cast<std::uint32_t>(ny) * uw + static_cast<std::uint32_t>(nx);
              if (distPtr[ni] < bestD) bestD = distPtr[ni];
            }
          }
          if (bestD != kUn && testAndClear(idx)) {
            distPtr[idx] = bestD + 1u;
            q8.push_back(idx);
          }
        }
      }
      std::size_t qh = 0;
      while (qh < q8.size()) {
        const std::uint32_t ci = q8[qh++];
        const std::uint32_t nd = distPtr[ci] + 1u;
        const std::uint32_t cy = ci / uw;
        const std::uint32_t cx = ci - (cy * uw);
        for (int dy = -1; dy <= 1; ++dy) {
          const std::int32_t ny = static_cast<std::int32_t>(cy) + dy;
          if (ny < 0 || ny >= h) continue;
          for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const std::int32_t nx = static_cast<std::int32_t>(cx) + dx;
            if (nx < 0 || nx >= w) continue;
            const std::uint32_t ni = static_cast<std::uint32_t>(ny) * uw + static_cast<std::uint32_t>(nx);
            if (testAndClear(ni)) {
              distPtr[ni] = nd;
              q8.push_back(ni);
            }
          }
        }
      }
    };
    seedFromUnvisDiag();

    // 2b. If any lab==1 islands still remain (e.g. rescued across 1..24px of faint haze),
    //     bridge through (lab==0 && 0<h8<=24) or mark directly at dNext so zero lab==1 stays kUn.
    if (visitedLab1 < totalLab1) {
      for (std::size_t wi = 0; wi < nWords; ++wi) {
        std::uint64_t m = uBits[wi];
        while (m != 0ULL) {
          const std::uint32_t idx = static_cast<std::uint32_t>((wi << 6) + std::countr_zero(m));
          m &= m - 1ULL;
          if (testAndClear(idx)) {
            distPtr[idx] = dNext;
          }
        }
      }
    }
  }

  // Deferred sequential AVX2 waveLevel fill (98%+ of interior pixels have h8 == 0 -> instant skip!)
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i vZero = _mm256_setzero_si256();
  for (; i + 32 <= n; i += 32) {
    const __m256i vH = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h8Ptr + i));
    if (_mm256_testz_si256(vH, vH)) {
      continue;
    }
    std::uint32_t m =
        ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(vH, vZero)));
    while (m != 0U) {
      const std::size_t bit = static_cast<std::size_t>(std::countr_zero(m));
      const std::size_t pi = i + bit;
      if (distPtr[pi] != kUn) {
        wlvlPtr[pi] = h8Ptr[pi];
      }
      m &= m - 1U;
    }
  }
#endif
  for (; i < n; ++i) {
    if (h8Ptr[i] != 0 && distPtr[i] != kUn) {
      wlvlPtr[i] = h8Ptr[i];
    }
  }
}

std::optional<std::pair<std::int32_t, std::int32_t>> snapMonotonicFringe(
    std::span<const std::uint8_t> h8, std::span<const std::uint8_t> zeroM,
    std::span<const std::uint8_t> vm, std::int32_t width, std::int32_t height, std::int32_t sy,
    std::int32_t sx) noexcept {
  const auto start = findBestFringeAxisStep(h8, width, height, sy, sx);
  if (!start.has_value()) {
    return std::nullopt;
  }
  std::int32_t cy = start->first;
  std::int32_t cx = start->second;
  for (std::int32_t step = 0; step < 4; ++step) {
    const std::size_t ci = idx2d(cx, cy, width);
    const bool isZero = !zeroM.empty() ? (zeroM[ci] != 0) : (h8[ci] == 0);
    if (isZero || (!vm.empty() && vm[ci] != 0)) {
      return std::pair<std::int32_t, std::int32_t>{cy, cx};
    }
    if (!stepDownhill8(h8, width, height, cy, cx)) {
      break;
    }
  }
  const std::size_t ci = idx2d(cx, cy, width);
  const bool isZero = !zeroM.empty() ? (zeroM[ci] != 0) : (h8[ci] == 0);
  if (isZero || (!vm.empty() && vm[ci] != 0)) {
    return std::pair<std::int32_t, std::int32_t>{cy, cx};
  }
  return std::nullopt;
}

std::vector<std::int8_t> computeRegions(std::span<const std::uint8_t> h8, std::int32_t width,
                                        std::int32_t height, std::int32_t sx, std::int32_t sy,
                                        std::span<const std::uint8_t> bgO, std::int32_t gap,
                                        SmartFillTrace* trace, const JobContext* job) {
  const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (sx < 0 || sx >= width || sy < 0 || sy >= height || (job != nullptr && job->cancelled())) {
    return std::vector<std::int8_t>(n, 0);
  }
  const std::int32_t sVal = h8[idx2d(sx, sy, width)];
  if (sVal >= 255) {
    return std::vector<std::int8_t>(n, 0);
  }
  if (gap > 0 && sVal == 0) {
    const std::vector<std::uint8_t> zeroM = buildZeroMask(h8);
    if (auto gapped = computeGapClosedRegions(h8, zeroM, bgO, width, height, sx, sy, gap, trace)) {
      return *gapped;
    }
  }
  const bool hasAa = detectHasAa(h8);
  const std::vector<std::uint8_t> vm =
      hasAa ? computeValleyMask(h8, width, height) : std::vector<std::uint8_t>{};
  const std::size_t si = idx2d(sx, sy, width);
  if (sVal == 0 || (!vm.empty() && vm[si] != 0)) {
    return finishRegionsFromSeed(h8, vm, bgO, width, height, sy, sx, hasAa, trace, job);
  }
  if (!vm.empty()) {
    if (const auto nb = findBestNeighborValley(h8, vm, width, height, sy, sx, sVal)) {
      return finishRegionsFromSeed(h8, vm, bgO, width, height, nb->first, nb->second, hasAa, trace,
                                   job);
    }
  }
  if (const auto snapped = snapMonotonicFringe(h8, {}, vm, width, height, sy, sx)) {
    return finishRegionsFromSeed(h8, vm, bgO, width, height, snapped->first, snapped->second, hasAa,
                                 trace, job);
  }
  const std::vector<std::uint8_t> zeroM = buildZeroMask(h8);
  const std::vector<std::uint8_t>& vmFull =
      vm.empty() ? std::vector<std::uint8_t>(n, 0) : vm;
  return computeMicroPitFallback(h8, zeroM, vmFull, bgO, width, height, sx, sy, hasAa, trace);
}

}  // namespace sf::fill::smart
