#include "smart_fill.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "smart_fill_cache.hpp"

namespace sf::fill::smart {
namespace {

using detail::ActiveBoxData;
using detail::CachedTileReader;
using detail::cancelledError;
using detail::checkCancelled;
using detail::HaloWindow;
using detail::readHaloWindow;
using detail::stage1HaloFor;
using detail::TileCoordKey;
using detail::TileLruCache;
using detail::UnmixedTile;
using detail::UnmixEnv;

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return detail::tiledIdx2d(x, y, width);
}

bool tileHasRimPixel(const RimMaskResult& rim, std::int32_t ox0, std::int32_t oy0, std::int32_t ox1,
                     std::int32_t oy1) noexcept {
  const std::int32_t rw = rim.x1 - rim.x0;
  for (std::int32_t y = oy0; y < oy1; ++y) {
    for (std::int32_t x = ox0; x < ox1; ++x) {
      if (rim.mask[idx2d(x - rim.x0, y - rim.y0, rw)] != 0) {
        return true;
      }
    }
  }
  return false;
}

Result<void> voteRimTile(CachedTileReader& reader, const RimMaskResult& rim, std::int32_t tx,
                         std::int32_t ty, std::int32_t x1, std::int32_t y1, std::int32_t width,
                         std::int32_t height, std::int32_t h1, Rgba8 seedPx, SmartFillMode mode,
                         std::span<const Rgb8> candInks, SmartFillCounts* counts, RimVotes& tot) {
  if (checkCancelled(reader.job())) {
    return cancelledError("during rim validation");
  }
  const std::int32_t oy0 = std::max(ty, rim.y0);
  const std::int32_t oy1 = std::min(y1, rim.y1);
  const std::int32_t ox0 = std::max(tx, rim.x0);
  const std::int32_t ox1 = std::min(x1, rim.x1);
  if (oy0 >= oy1 || ox0 >= ox1 || !tileHasRimPixel(rim, ox0, oy0, ox1, oy1)) {
    return {};
  }
  if (counts != nullptr) {
    ++counts->rimTiles;
  }
  Result<HaloWindow> hw = readHaloWindow(reader, tx, ty, x1, y1, width, height, h1);
  if (!hw.ok()) {
    return hw.error();
  }
  const std::int32_t pw = hw.value().px1 - hw.value().px0;
  const std::int32_t ph = hw.value().py1 - hw.value().py0;
  const std::int32_t rw = rim.x1 - rim.x0;
  std::vector<std::uint8_t> core(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
  for (std::int32_t y = oy0; y < oy1; ++y) {
    for (std::int32_t x = ox0; x < ox1; ++x) {
      core[idx2d(x - hw.value().px0, y - hw.value().py0, pw)] =
          rim.mask[idx2d(x - rim.x0, y - rim.y0, rw)];
    }
  }
  const RimVotes tv = rimVoteKnownInksTile(viewOf(hw.value().image), seedPx, mode, candInks, core);
  for (std::size_t k = 0; k < candInks.size(); ++k) {
    tot.support[k] += tv.support[k];
    tot.contra[k] += tv.contra[k];
  }
  return {};
}

Result<std::vector<Rgb8>> validateInksTiled(CachedTileReader& reader, std::int32_t width,
                                            std::int32_t height, std::int32_t sx, std::int32_t sy,
                                            Rgba8 seedPx, std::int32_t h1,
                                            const SmartFillOptions& options,
                                            SmartFillCounts* counts) {
  std::vector<Rgb8> candInks = dedupKnownInks(options.knownInks);
  if (candInks.empty() || options.mode == SmartFillMode::Below ||
      (options.mode == SmartFillMode::SameTransparent && seedPx.a == 0)) {
    return candInks;
  }
  std::optional<Error> readErr;
  const StopCheck stop = [&]() { return readErr.has_value() || checkCancelled(reader.job()); };
  const RimMaskResult rim = computeRimMaskAndBbox(
      width, height, sx, sy, seedPx, options.mode,
      [&](std::int32_t x, std::int32_t y) { return reader.readPixelBestEffort(x, y, readErr); },
      stop);
  if (readErr.has_value()) {
    return *readErr;
  }
  if (checkCancelled(reader.job())) {
    return cancelledError("during rim mask");
  }
  const std::int32_t ts = std::max(options.tileSize, 1);
  RimVotes tot;
  tot.support.assign(candInks.size(), 0);
  tot.contra.assign(candInks.size(), 0);
  for (std::int32_t ty = (rim.y0 / ts) * ts; ty < rim.y1; ty += ts) {
    const std::int32_t y1 = std::min(ty + ts, height);
    for (std::int32_t tx = (rim.x0 / ts) * ts; tx < rim.x1; tx += ts) {
      const Result<void> ok = voteRimTile(reader, rim, tx, ty, std::min(tx + ts, width), y1, width,
                                          height, h1, seedPx, options.mode, candInks, counts, tot);
      if (!ok.ok()) {
        return ok.error();
      }
    }
  }
  return filterValidatedInks(candInks, tot);
}

UnmixedTile cropUnmixedTile(const UnmixResult& um, std::int32_t tx, std::int32_t ty,
                            std::int32_t px0, std::int32_t py0, std::int32_t pw, std::int32_t tw,
                            std::int32_t th, std::span<const FoundStrength> foundStrength) {
  UnmixedTile ut;
  ut.w = tw;
  ut.h = th;
  const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
  ut.wF.resize(tn);
  ut.aInkF.resize(tn);
  ut.h8.resize(tn);
  const bool hasBgO = !um.bgO.empty();
  if (hasBgO) {
    ut.bgO.resize(tn, 0);
  }
  for (std::int32_t y = 0; y < th; ++y) {
    for (std::int32_t x = 0; x < tw; ++x) {
      const std::size_t src = idx2d((tx - px0) + x, (ty - py0) + y, pw);
      const std::size_t dst = idx2d(x, y, tw);
      ut.wF[dst] = um.wF[src];
      ut.aInkF[dst] = um.aInkF[src];
      ut.h8[dst] = um.h8[src];
      if (hasBgO) {
        ut.bgO[dst] = um.bgO[src];
      }
    }
  }
  if (!foundStrength.empty() && um.info.has_value()) {
    StrengthTileOut applied =
        applyStrengthTile(ut.wF, ut.aInkF, *um.info, foundStrength, tw, th, ty - py0, tx - px0);
    ut.wF = std::move(applied.wF);
    ut.aInkF = std::move(applied.aInkF);
    ut.h8 = std::move(applied.h8);
  }
  return ut;
}

void applyBoundToTile(UnmixedTile& ut, std::span<const std::uint8_t> bound) noexcept {
  const std::size_t n = std::min(ut.h8.size(), bound.size());
  const bool hasBg = !ut.bgO.empty();
  for (std::size_t i = 0; i < n; ++i) {
    if (bound[i] == 0) {
      ut.wF[i] = 0.0;
      ut.aInkF[i] = 0.0;
      ut.h8[i] = 255;
      if (hasBg) {
        ut.bgO[i] = 0;
      }
    }
  }
}

void applyOverrideToTile(UnmixedTile& ut, std::span<const std::uint8_t> ov,
                         const std::vector<std::uint8_t>* bound) noexcept {
  const std::size_t n = std::min(ut.h8.size(), ov.size());
  const bool hasBg = !ut.bgO.empty();
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint8_t mode = ov[i];
    if (mode == 1) {
      // Virtual Dam (Close Off / Retro-active Unfill): solid barrier wall
      ut.wF[i] = 0.0;
      ut.aInkF[i] = 0.0;
      ut.h8[i] = 255;
      if (hasBg) ut.bgO[i] = 0;
    } else if (mode >= 3) {
      // Subpixel virtual dam centerline strip: acts as a solid Stage-2 barrier (h8=255)
      // while preserving original wF/aInkF so Stage-3/4 can paint exact near-side coverage
      // right along the center of the dam line without painting over real ink walls.
      ut.h8[i] = 255;
      if (hasBg) ut.bgO[i] = 0;
    } else if (mode == 2) {
      // Virtual Opening (Let Through): clear passage unless clipped by selection bound
      if (bound != nullptr && i < bound->size() && (*bound)[i] == 0) continue;
      ut.wF[i] = 1.0;
      ut.aInkF[i] = 0.0;
      ut.h8[i] = 0;
      if (hasBg) ut.bgO[i] = 0;
    }
  }
}

std::mutex& stage3PoolMutex() noexcept {
  static std::mutex m;
  return m;
}

std::vector<Stage3Scratch>& stage3PoolStorage() noexcept {
  static std::vector<Stage3Scratch> pool;
  return pool;
}

struct ScopedStage3ScratchPool {
  std::vector<Stage3Scratch> scratches;

  explicit ScopedStage3ScratchPool(std::size_t count) {
    std::lock_guard<std::mutex> lk(stage3PoolMutex());
    auto& pool = stage3PoolStorage();
    scratches.reserve(count);
    while (!pool.empty() && scratches.size() < count) {
      scratches.push_back(std::move(pool.back()));
      pool.pop_back();
    }
    if (scratches.size() < count) {
      scratches.resize(count);
    }
  }

  ~ScopedStage3ScratchPool() {
    std::lock_guard<std::mutex> lk(stage3PoolMutex());
    auto& pool = stage3PoolStorage();
    constexpr std::size_t kMaxKeep = 12;
    for (auto& s : scratches) {
      if (pool.size() < kMaxKeep) {
        pool.push_back(std::move(s));
      }
    }
  }
};

template <typename Fn>
void runParallelWork(std::size_t itemCount, std::size_t maxThreads, Fn&& fn) {
  const std::size_t nThreads = std::min(itemCount, maxThreads);
  if (nThreads <= 1) {
    for (std::size_t i = 0; i < itemCount; ++i) {
      fn(i, std::size_t{0});
    }
    return;
  }
  std::atomic<std::size_t> nextIdx{0};
  std::atomic<std::size_t> nextSlot{1};
#ifdef _WIN32
  struct TpCtx {
    std::atomic<std::size_t>* nextIdx;
    std::atomic<std::size_t>* nextSlot;
    std::size_t itemCount;
    std::remove_reference_t<Fn>* fn;
  };
  TpCtx tpCtx{&nextIdx, &nextSlot, itemCount, &fn};
  PTP_WORK tpWork = CreateThreadpoolWork(
      [](PTP_CALLBACK_INSTANCE, PVOID ctxPtr, PTP_WORK) {
        auto* c = static_cast<TpCtx*>(ctxPtr);
        const std::size_t slot = c->nextSlot->fetch_add(1, std::memory_order_relaxed);
        while (true) {
          const std::size_t wi = c->nextIdx->fetch_add(1, std::memory_order_relaxed);
          if (wi >= c->itemCount) {
            break;
          }
          (*c->fn)(wi, slot);
        }
      },
      &tpCtx, nullptr);
  if (tpWork != nullptr) {
    for (std::size_t t = 1; t < nThreads; ++t) {
      SubmitThreadpoolWork(tpWork);
    }
    while (true) {
      const std::size_t wi = nextIdx.fetch_add(1, std::memory_order_relaxed);
      if (wi >= itemCount) {
        break;
      }
      fn(wi, std::size_t{0});
    }
    WaitForThreadpoolWorkCallbacks(tpWork, FALSE);
    CloseThreadpoolWork(tpWork);
    return;
  }
#endif
  auto workerFn = [&](std::size_t slot) {
    while (true) {
      const std::size_t wi = nextIdx.fetch_add(1, std::memory_order_relaxed);
      if (wi >= itemCount) {
        break;
      }
      fn(wi, slot);
    }
  };
  std::vector<std::thread> workers;
  workers.reserve(nThreads - 1);
  for (std::size_t t = 1; t < nThreads; ++t) {
    workers.emplace_back(workerFn, t);
  }
  workerFn(0);
  for (auto& th : workers) {
    th.join();
  }
}

bool tileAllMatchesSeed(const ImageRgba8& img, Rgba8 seedPx, SmartFillMode mode) noexcept {
  const std::size_t n = img.pixels.size();
  if (n == 0) {
    return true;
  }
  const std::uint32_t* p32 = reinterpret_cast<const std::uint32_t*>(img.pixels.data());
  if ((mode == SmartFillMode::Below && seedPx.a < 255) || seedPx.a == 0) {
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i vAlphaMask = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    for (; i + 8 <= n; i += 8) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p32 + i));
      if (!_mm256_testz_si256(v, vAlphaMask)) {
        return false;
      }
    }
#endif
    for (; i < n; ++i) {
      if ((p32[i] & 0xFF000000u) != 0u) {
        return false;
      }
    }
    return true;
  }
  // Never ignore alpha in SameOpaque: on transparent layers or multi-layer canvases with Paper
  // hidden, transparent (0,0,0,0) tiles MUST NOT match an opaque black (0,0,0,255) seed!
  const Rgba8 targetPx =
      (mode == SmartFillMode::SameOpaque) ? Rgba8{seedPx.r, seedPx.g, seedPx.b, 255} : seedPx;
  constexpr std::uint32_t mask = 0xFFFFFFFFu;
  std::uint32_t seedPacked = 0;
  std::memcpy(&seedPacked, &targetPx, 4);
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i vMask = _mm256_set1_epi32(static_cast<int>(mask));
  const __m256i vSeed = _mm256_set1_epi32(static_cast<int>(seedPacked));
  for (; i + 8 <= n; i += 8) {
    const __m256i v = _mm256_and_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p32 + i)), vMask);
    const __m256i diff = _mm256_xor_si256(v, vSeed);
    if (!_mm256_testz_si256(diff, diff)) {
      return false;
    }
  }
#endif
  for (; i < n; ++i) {
    if ((p32[i] & mask) != seedPacked) {
      return false;
    }
  }
  return true;
}

Result<const UnmixedTile*> ensureUnmixTile(TileLruCache<UnmixedTile>& tileCache,
                                           const UnmixEnv& env, std::int32_t ty, std::int32_t tx) {
  if (checkCancelled(env.job)) {
    return cancelledError("before unmixing a tile");
  }
  const TileCoordKey key{ty, tx};
  if (const UnmixedTile* hit = tileCache.find(key); hit != nullptr) {
    return hit;
  }
  const std::int32_t ts = std::max(env.options->tileSize, 1);
  const std::int32_t y1 = std::min(ty + ts, env.height);
  const std::int32_t x1 = std::min(tx + ts, env.width);
  const std::int32_t tw = x1 - tx;
  const std::int32_t th = y1 - ty;
  UnmixedTile ut;
  if (env.h1 == 0 && env.foundStrength.empty() &&
      ((env.options->mode == SmartFillMode::Below && env.seedPx.a < 255) || env.seedPx.a == 0) &&
      env.options->mode != SmartFillMode::SameTransparent) {
    // Zero-halo Path A fast path (100% bit-exact with unmixPathA + cropUnmixedTile):
    Result<const ImageRgba8*> tileRes = env.reader->tileAt(tx, ty);
    if (!tileRes.ok()) {
      return tileRes.error();
    }
    const ImageRgba8& img = *tileRes.value();
    const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
    ut.w = tw;
    ut.h = th;
    ut.wF.resize(tn);
    ut.aInkF.resize(tn);
    ut.h8.resize(tn);
    constexpr double kInv255 = 1.0 / 255.0;
    const Rgba8* px = img.pixels.data();
    double* wF = ut.wF.data();
    double* aInkF = ut.aInkF.data();
    std::uint8_t* h8 = ut.h8.data();
    for (std::size_t i = 0; i < tn; ++i) {
      const std::uint8_t a = px[i].a;
      const double af = static_cast<double>(a) * kInv255;
      h8[i] = a;
      aInkF[i] = af;
      wF[i] = 1.0 - af;
    }
  } else {
    // Fast uniform-seed check on center tile alone BEFORE reading 9-tile HaloWindow!
    Result<const ImageRgba8*> centerRes = env.reader->tileAt(tx, ty);
    if (!centerRes.ok()) {
      return centerRes.error();
    }
    if (tileAllMatchesSeed(*centerRes.value(), env.seedPx, env.options->mode)) {
      const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
      ut.w = tw;
      ut.h = th;
      ut.wF.assign(tn, 1.0);
      ut.aInkF.assign(tn, 0.0);
      ut.h8.assign(tn, 0);
    } else {
      Result<HaloWindow> hw =
          readHaloWindow(*env.reader, tx, ty, x1, y1, env.width, env.height, env.h1);
      if (!hw.ok()) {
        return hw.error();
      }
      const std::int32_t px0 = hw.value().px0;
      const std::int32_t py0 = hw.value().py0;
      const std::int32_t pw = hw.value().px1 - px0;
      const std::int32_t ph = hw.value().py1 - py0;
      std::vector<std::uint8_t> core(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
      for (std::int32_t y = ty; y < y1; ++y) {
        std::memset(core.data() + idx2d(tx - px0, y - py0, pw), 1, static_cast<std::size_t>(tw));
      }
      const UnmixResult um = unmixTile(viewOf(hw.value().image), env.seedPx, env.options->mode,
                                       env.validatedInks, core, true, {}, env.options->tolerance);
      ut = cropUnmixedTile(um, tx, ty, px0, py0, pw, tw, th, env.foundStrength);
    }
  }
  Result<const std::vector<std::uint8_t>*> bound = env.reader->boundAt(tx, ty);
  if (!bound.ok()) {
    return bound.error();
  }
  if (bound.value() != nullptr) {
    applyBoundToTile(ut, *bound.value());
  }
  Result<const std::vector<std::uint8_t>*> ov = env.reader->overrideAt(tx, ty);
  if (!ov.ok()) {
    return ov.error();
  }
  if (ov.value() != nullptr) {
    applyOverrideToTile(ut, *ov.value(), bound.value());
  }
  if (env.counts != nullptr) {
    ++env.counts->unmixTiles;
  }
  const UnmixedTile* stored = tileCache.put(key, std::move(ut));
  if (env.counts != nullptr) {
    env.counts->peakCachedUnmixTiles = std::max(env.counts->peakCachedUnmixTiles, tileCache.peak());
  }
  return stored;
}

inline bool isPathADirectEnv(const UnmixEnv& env) noexcept {
  return env.h1 == 0 && env.foundStrength.empty() &&
         ((env.options->mode == SmartFillMode::Below && env.seedPx.a < 255) ||
          env.seedPx.a == 0) &&
         env.options->mode != SmartFillMode::SameTransparent;
}

inline void extractAlphaToH8(const Rgba8* px, std::uint8_t* dst, std::size_t n) noexcept {
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i shuf = _mm256_setr_epi8(
      3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  for (; i + 32 <= n; i += 32) {
    const __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(px + i));
    const __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(px + i + 8));
    const __m256i p2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(px + i + 16));
    const __m256i p3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(px + i + 24));
    const __m256i a0 = _mm256_shuffle_epi8(p0, shuf);
    const __m256i a1 = _mm256_shuffle_epi8(p1, shuf);
    const __m256i a2 = _mm256_shuffle_epi8(p2, shuf);
    const __m256i a3 = _mm256_shuffle_epi8(p3, shuf);
    const __m256i lo01 = _mm256_unpacklo_epi32(a0, a1);
    const __m256i lo23 = _mm256_unpacklo_epi32(a2, a3);
    // Lane 0 of lo01 has [p0_lo(4B), p1_lo(4B)], lane 1 has [p0_hi(4B), p1_hi(4B)]
    // Pack into [p0(8B), p1(8B), p2(8B), p3(8B)]
    const __m128i x0 = _mm256_castsi256_si128(lo01);
    const __m128i x1 = _mm256_extracti128_si256(lo01, 1);
    const __m128i x2 = _mm256_castsi256_si128(lo23);
    const __m128i x3 = _mm256_extracti128_si256(lo23, 1);
    const __m128i q0 = _mm_unpacklo_epi32(x0, x1);  // p0_lo(4), p0_hi(4), p1_lo(4), p1_hi(4)
    const __m128i q1 = _mm_unpacklo_epi32(x2, x3);  // p2_lo(4), p2_hi(4), p3_lo(4), p3_hi(4)
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), q0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 16), q1);
  }
#endif
  for (; i < n; ++i) {
    dst[i] = px[i].a;
  }
}

struct SeedTileMask {
  std::int32_t tx = 0;
  std::int32_t ty = 0;
  std::int32_t tw = 0;
  std::int32_t th = 0;
  std::vector<std::uint8_t> vis;  // bit 0 = visited, bit 1 = eq
  std::vector<std::uint8_t> h8;   // populated only when Path A direct (with bound + override)
};

struct SeedTileGrid {
  std::int32_t ts = 256;
  std::int32_t gridW = 0;
  std::int32_t gridH = 0;
  bool hasH8 = false;
  std::vector<std::unique_ptr<SeedTileMask>> tiles;

  [[nodiscard]] const SeedTileMask* find(std::int32_t tx, std::int32_t ty) const noexcept {
    if (!hasH8 || gridW <= 0 || gridH <= 0) {
      return nullptr;
    }
    const std::int32_t btx = tx / ts;
    const std::int32_t bty = ty / ts;
    if (btx < 0 || btx >= gridW || bty < 0 || bty >= gridH) {
      return nullptr;
    }
    return tiles[(static_cast<std::size_t>(bty) * static_cast<std::size_t>(gridW)) +
                 static_cast<std::size_t>(btx)]
        .get();
  }
};

void copyTileIntoBox(const UnmixedTile& ut, std::int32_t tx, std::int32_t ty, ActiveBoxData& box,
                     bool& anyBgO) {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t oy0 = std::max(ty, box.ay0);
  const std::int32_t oy1 = std::min(ty + ut.h, box.ay1);
  const std::int32_t ox0 = std::max(tx, box.ax0);
  const std::int32_t ox1 = std::min(tx + ut.w, box.ax1);
  const std::size_t rowLen = static_cast<std::size_t>(ox1 - ox0);
  if (rowLen == 0 || oy0 >= oy1) {
    return;
  }
  const bool hasBg = !ut.bgO.empty();
  for (std::int32_t y = oy0; y < oy1; ++y) {
    const std::size_t srcOff = idx2d(ox0 - tx, y - ty, ut.w);
    const std::size_t dstOff = idx2d(ox0 - box.ax0, y - box.ay0, bw);
    std::memcpy(box.h8.data() + dstOff, ut.h8.data() + srcOff, rowLen);
  }
  if (hasBg) {
    for (std::int32_t y = oy0; y < oy1; ++y) {
      const std::size_t srcOff = idx2d(ox0 - tx, y - ty, ut.w);
      const std::size_t dstOff = idx2d(ox0 - box.ax0, y - box.ay0, bw);
      const std::uint8_t* srcBg = ut.bgO.data() + srcOff;
      if (!anyBgO) {
        for (std::size_t x = 0; x < rowLen; ++x) {
          if (srcBg[x] != 0) {
            anyBgO = true;
            box.bgO.assign(box.h8.size(), 0);
            break;
          }
        }
      }
      if (anyBgO) {
        std::memcpy(box.bgO.data() + dstOff, srcBg, rowLen);
      }
    }
  }
}

void copyH8TileIntoBox(const std::uint8_t* srcH8, std::int32_t tw, std::int32_t th, std::int32_t tx,
                       std::int32_t ty, ActiveBoxData& box) noexcept {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t oy0 = std::max(ty, box.ay0);
  const std::int32_t oy1 = std::min(ty + th, box.ay1);
  const std::int32_t ox0 = std::max(tx, box.ax0);
  const std::int32_t ox1 = std::min(tx + tw, box.ax1);
  const std::size_t rowLen = static_cast<std::size_t>(ox1 - ox0);
  if (rowLen == 0 || oy0 >= oy1) {
    return;
  }
  for (std::int32_t y = oy0; y < oy1; ++y) {
    const std::size_t srcOff = idx2d(ox0 - tx, y - ty, tw);
    const std::size_t dstOff = idx2d(ox0 - box.ax0, y - box.ay0, bw);
    std::memcpy(box.h8.data() + dstOff, srcH8 + srcOff, rowLen);
  }
}

Result<void> assembleBox(TileLruCache<UnmixedTile>& tileCache, const UnmixEnv& env,
                         const SeedTileGrid* seedGrid, ActiveBoxData& box) {
  const std::int32_t ts = std::max(env.options->tileSize, 1);
  const std::size_t n =
      static_cast<std::size_t>(box.ax1 - box.ax0) * static_cast<std::size_t>(box.ay1 - box.ay0);
  box.h8.assign(n, 0);
  box.bgO.clear();
  bool anyBgO = false;

  if (isPathADirectEnv(env)) {
    // Path A direct h8 extraction: skips wF/aInkF 512KB VirtualAllocs and reuses seedGrid h8!
    std::vector<std::uint8_t> tmpH8;
    for (std::int32_t ty = (box.ay0 / ts) * ts; ty < box.ay1; ty += ts) {
      const std::int32_t y1 = std::min(ty + ts, env.height);
      const std::int32_t th = y1 - ty;
      for (std::int32_t tx = (box.ax0 / ts) * ts; tx < box.ax1; tx += ts) {
        if (checkCancelled(env.job)) {
          return cancelledError("during Path A box assembly");
        }
        const std::int32_t x1 = std::min(tx + ts, env.width);
        const std::int32_t tw = x1 - tx;
        if (seedGrid != nullptr) {
          if (const SeedTileMask* cached = seedGrid->find(tx, ty);
              cached != nullptr && !cached->h8.empty()) {
            copyH8TileIntoBox(cached->h8.data(), cached->tw, cached->th, tx, ty, box);
            continue;
          }
        }
        Result<const ImageRgba8*> tileRes = env.reader->tileAt(tx, ty);
        if (!tileRes.ok()) {
          return tileRes.error();
        }
        Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tx, ty);
        if (!boundRes.ok()) {
          return boundRes.error();
        }
        Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tx, ty);
        if (!ovRes.ok()) {
          return ovRes.error();
        }
        const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
        tmpH8.resize(tn);
        extractAlphaToH8(tileRes.value()->pixels.data(), tmpH8.data(), tn);
        const std::vector<std::uint8_t>* bound = boundRes.value();
        if (bound != nullptr) {
          const std::uint8_t* bPtr = bound->data();
          const std::size_t bn = std::min(tn, bound->size());
          for (std::size_t i = 0; i < bn; ++i) {
            if (bPtr[i] == 0) {
              tmpH8[i] = 255;
            }
          }
        }
        const std::vector<std::uint8_t>* ov = ovRes.value();
        if (ov != nullptr) {
          const std::uint8_t* oPtr = ov->data();
          const std::size_t on = std::min(tn, ov->size());
          for (std::size_t i = 0; i < on; ++i) {
            if (oPtr[i] == 1 || oPtr[i] >= 3) {
              tmpH8[i] = 255;
            } else if (oPtr[i] == 2) {
              if (bound == nullptr || i >= bound->size() || (*bound)[i] != 0) {
                tmpH8[i] = 0;
              }
            }
          }
        }
        copyH8TileIntoBox(tmpH8.data(), tw, th, tx, ty, box);
      }
    }
    return {};
  }

  if (env.job != nullptr) {
    for (std::int32_t ty = (box.ay0 / ts) * ts; ty < box.ay1; ty += ts) {
      for (std::int32_t tx = (box.ax0 / ts) * ts; tx < box.ax1; tx += ts) {
        Result<const UnmixedTile*> got = ensureUnmixTile(tileCache, env, ty, tx);
        if (!got.ok()) {
          return got.error();
        }
        copyTileIntoBox(*got.value(), tx, ty, box, anyBgO);
      }
    }
    return {};
  }

  // Parallel non-Path-A box assembly:
  // 1) Pure uniform-seed tiles (no bound/override) skip HaloWindow + unmixTile completely (0.01ms)!
  // 2) Boundary tiles batch HaloWindow reads on calling thread, run unmixTile in parallel on Win32 TP!
  struct PendingUnmix {
    std::int32_t tx = 0;
    std::int32_t ty = 0;
    std::int32_t tw = 0;
    std::int32_t th = 0;
    HaloWindow hw;
    const std::vector<std::uint8_t>* bound = nullptr;
    const std::vector<std::uint8_t>* ov = nullptr;
    UnmixedTile ut;
  };
  const std::size_t maxWorkers =
      std::min<std::size_t>(std::max<std::size_t>(1, std::thread::hardware_concurrency()), 12);
  constexpr std::size_t kUnmixBatchCap = 12;
  std::vector<PendingUnmix> batch;
  batch.reserve(kUnmixBatchCap);

  auto flushUnmixBatch = [&]() {
    if (batch.empty()) {
      return;
    }
    runParallelWork(batch.size(), maxWorkers, [&](std::size_t bi, std::size_t) {
      PendingUnmix& item = batch[bi];
      const std::int32_t px0 = item.hw.px0;
      const std::int32_t py0 = item.hw.py0;
      const std::int32_t pw = item.hw.px1 - px0;
      const std::int32_t ph = item.hw.py1 - py0;
      std::vector<std::uint8_t> core(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
      for (std::int32_t y = item.ty; y < item.ty + item.th; ++y) {
        std::memset(core.data() + idx2d(item.tx - px0, y - py0, pw), 1,
                    static_cast<std::size_t>(item.tw));
      }
      const UnmixResult um = unmixTile(viewOf(item.hw.image), env.seedPx, env.options->mode,
                                       env.validatedInks, core, true, {}, env.options->tolerance);
      item.ut = cropUnmixedTile(um, item.tx, item.ty, px0, py0, pw, item.tw, item.th,
                                env.foundStrength);
      if (item.bound != nullptr) {
        applyBoundToTile(item.ut, *item.bound);
      }
      if (item.ov != nullptr) {
        applyOverrideToTile(item.ut, *item.ov, item.bound);
      }
    });
    for (PendingUnmix& item : batch) {
      if (env.counts != nullptr) {
        ++env.counts->unmixTiles;
      }
      const TileCoordKey key{item.ty, item.tx};
      const UnmixedTile* stored = tileCache.put(key, std::move(item.ut));
      if (env.counts != nullptr) {
        env.counts->peakCachedUnmixTiles =
            std::max(env.counts->peakCachedUnmixTiles, tileCache.peak());
      }
      copyTileIntoBox(*stored, item.tx, item.ty, box, anyBgO);
    }
    batch.clear();
  };

  for (std::int32_t ty = (box.ay0 / ts) * ts; ty < box.ay1; ty += ts) {
    const std::int32_t y1 = std::min(ty + ts, env.height);
    const std::int32_t th = y1 - ty;
    for (std::int32_t tx = (box.ax0 / ts) * ts; tx < box.ax1; tx += ts) {
      const std::int32_t x1 = std::min(tx + ts, env.width);
      const std::int32_t tw = x1 - tx;
      const TileCoordKey key{ty, tx};
      if (const UnmixedTile* hit = tileCache.find(key); hit != nullptr) {
        copyTileIntoBox(*hit, tx, ty, box, anyBgO);
        continue;
      }
      Result<const ImageRgba8*> centerRes = env.reader->tileAt(tx, ty);
      if (!centerRes.ok()) {
        return centerRes.error();
      }
      Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tx, ty);
      if (!boundRes.ok()) {
        return boundRes.error();
      }
      Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tx, ty);
      if (!ovRes.ok()) {
        return ovRes.error();
      }
      if (tileAllMatchesSeed(*centerRes.value(), env.seedPx, env.options->mode)) {
        if (boundRes.value() == nullptr && ovRes.value() == nullptr) {
          // box.h8 is already zero-initialized; uniform-seed tile has h8=0, bgO=0!
          continue;
        }
        const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
        UnmixedTile ut;
        ut.w = tw;
        ut.h = th;
        ut.wF.assign(tn, 1.0);
        ut.aInkF.assign(tn, 0.0);
        ut.h8.assign(tn, 0);
        if (boundRes.value() != nullptr) {
          applyBoundToTile(ut, *boundRes.value());
        }
        if (ovRes.value() != nullptr) {
          applyOverrideToTile(ut, *ovRes.value(), boundRes.value());
        }
        copyTileIntoBox(ut, tx, ty, box, anyBgO);
        continue;
      }
      Result<HaloWindow> hw =
          readHaloWindow(*env.reader, tx, ty, x1, y1, env.width, env.height, env.h1);
      if (!hw.ok()) {
        return hw.error();
      }
      PendingUnmix item;
      item.tx = tx;
      item.ty = ty;
      item.tw = tw;
      item.th = th;
      item.hw = std::move(hw).value();
      item.bound = boundRes.value();
      item.ov = ovRes.value();
      batch.push_back(std::move(item));
      if (batch.size() >= kUnmixBatchCap) {
        flushUnmixBatch();
      }
    }
  }
  flushUnmixBatch();
  return {};
}

RectI initialRawSeedBbox(CachedTileReader& reader, std::int32_t width, std::int32_t height,
                         std::int32_t sx, std::int32_t sy, Rgba8 seedPx, SmartFillMode mode,
                         bool keepPathAH8, SeedTileGrid& outGrid, std::optional<Error>& readErr) {
  if (checkCancelled(reader.job())) {
    return RectI{sy, sy + 1, sx, sx + 1};
  }
  const bool checkZeroAlpha = ((mode == SmartFillMode::Below && seedPx.a < 255) ||
                               (mode != SmartFillMode::SameOpaque && seedPx.a == 0));
  const bool opaqueOnly = (mode == SmartFillMode::SameOpaque);
  const Rgba8 targetSeed =
      checkZeroAlpha ? Rgba8{0, 0, 0, 0}
                     : (opaqueOnly ? Rgba8{seedPx.r, seedPx.g, seedPx.b, 255} : seedPx);
  std::uint32_t targetPacked = 0;
  std::memcpy(&targetPacked, &targetSeed, 4);

  const std::int32_t ts = reader.tileSize();
  const std::int32_t gridW = (width + ts - 1) / ts;
  const std::int32_t gridH = (height + ts - 1) / ts;

  outGrid.ts = ts;
  outGrid.gridW = gridW;
  outGrid.gridH = gridH;
  outGrid.hasH8 = keepPathAH8;
  outGrid.tiles.clear();
  outGrid.tiles.resize(static_cast<std::size_t>(gridW) * static_cast<std::size_t>(gridH));

  auto getTile = [&](std::int32_t btx, std::int32_t bty) -> SeedTileMask* {
    const std::size_t gi =
        (static_cast<std::size_t>(bty) * static_cast<std::size_t>(gridW)) +
        static_cast<std::size_t>(btx);
    if (SeedTileMask* existing = outGrid.tiles[gi].get(); existing != nullptr) {
      return existing;
    }
    if (readErr.has_value() || checkCancelled(reader.job())) {
      return nullptr;
    }
    const std::int32_t tx = btx * ts;
    const std::int32_t ty = bty * ts;
    Result<const ImageRgba8*> inRes = reader.tileAt(tx, ty);
    if (!inRes.ok()) {
      readErr = inRes.error();
      return nullptr;
    }
    Result<const std::vector<std::uint8_t>*> bRes = reader.boundAt(tx, ty);
    if (!bRes.ok()) {
      readErr = bRes.error();
      return nullptr;
    }
    const std::vector<std::uint8_t>* ov = nullptr;
    {
      Result<const std::vector<std::uint8_t>*> oRes = reader.overrideAt(tx, ty);
      if (!oRes.ok()) {
        readErr = oRes.error();
        return nullptr;
      }
      ov = oRes.value();
    }
    const ImageRgba8& tile = *inRes.value();
    const std::vector<std::uint8_t>* bound = bRes.value();
    auto blk = std::make_unique<SeedTileMask>();
    blk->tx = tx;
    blk->ty = ty;
    blk->tw = tile.width;
    blk->th = tile.height;
    const std::size_t n =
        static_cast<std::size_t>(tile.width) * static_cast<std::size_t>(tile.height);
    blk->vis.assign(n, 0);
    const Rgba8* px = tile.pixels.data();
    std::uint8_t* vis = blk->vis.data();
    // bit 1 (0x02) = eq, bit 0 (0x01) = visited
    if (bound == nullptr) {
      const std::uint32_t* p32 = reinterpret_cast<const std::uint32_t*>(px);
      std::size_t i = 0;
#if defined(__AVX2__)
      const __m256i vTgt = _mm256_set1_epi32(static_cast<int>(targetPacked));
      const __m256i shuf = _mm256_setr_epi8(
          0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
      const __m128i vTwo = _mm_set1_epi8(2);
      for (; i + 16 <= n; i += 16) {
        const __m256i v0 = _mm256_cmpeq_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p32 + i)), vTgt);
        const __m256i v1 = _mm256_cmpeq_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p32 + i + 8)), vTgt);
        const __m256i s0 = _mm256_shuffle_epi8(v0, shuf);
        const __m256i s1 = _mm256_shuffle_epi8(v1, shuf);
        const __m256i lo = _mm256_unpacklo_epi32(s0, s1);
        const __m128i x0 = _mm256_castsi256_si128(lo);
        const __m128i x1 = _mm256_extracti128_si256(lo, 1);
        const __m128i packed = _mm_and_si128(_mm_unpacklo_epi32(x0, x1), vTwo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(vis + i), packed);
      }
#endif
      for (; i < n; ++i) {
        if (p32[i] == targetPacked) {
          vis[i] = 2;
        }
      }
    } else {
      const std::uint8_t* bPtr = bound->data();
      const std::uint32_t* p32 = reinterpret_cast<const std::uint32_t*>(px);
      for (std::size_t i = 0; i < n; ++i) {
        if (bPtr[i] != 0 && p32[i] == targetPacked) {
          vis[i] = 2;
        }
      }
    }
    if (ov != nullptr) {
      const std::uint8_t* oPtr = ov->data();
      const std::size_t on = std::min(n, ov->size());
      for (std::size_t i = 0; i < on; ++i) {
        if (oPtr[i] == 1 || oPtr[i] >= 3) {
          vis[i] = 0;
        } else if (oPtr[i] == 2) {
          if (bound == nullptr || i >= bound->size() || (*bound)[i] != 0) {
            vis[i] = 2;
          }
        }
      }
    }
    if (keepPathAH8) {
      blk->h8.resize(n);
      extractAlphaToH8(px, blk->h8.data(), n);
      if (bound != nullptr) {
        const std::uint8_t* bPtr = bound->data();
        const std::size_t bn = std::min(n, bound->size());
        for (std::size_t i = 0; i < bn; ++i) {
          if (bPtr[i] == 0) {
            blk->h8[i] = 255;
          }
        }
      }
      if (ov != nullptr) {
        const std::uint8_t* oPtr = ov->data();
        const std::size_t on = std::min(n, ov->size());
        for (std::size_t i = 0; i < on; ++i) {
          if (oPtr[i] == 1 || oPtr[i] >= 3) {
            blk->h8[i] = 255;
          } else if (oPtr[i] == 2) {
            if (bound == nullptr || i >= bound->size() || (*bound)[i] != 0) {
              blk->h8[i] = 0;
            }
          }
        }
      }
    }
    SeedTileMask* raw = blk.get();
    outGrid.tiles[gi] = std::move(blk);
    return raw;
  };

  SeedTileMask* startBlk = getTile(sx / ts, sy / ts);
  if (startBlk == nullptr || readErr.has_value() || checkCancelled(reader.job())) {
    return RectI{sy, sy + 1, sx, sx + 1};
  }
  const std::size_t startIdx = idx2d(sx - startBlk->tx, sy - startBlk->ty, startBlk->tw);
  if ((startBlk->vis[startIdx] & 2u) == 0u) {
    return RectI{sy, sy + 1, sx, sx + 1};
  }

  std::int32_t minY = sy;
  std::int32_t maxY = sy;
  std::int32_t minX = sx;
  std::int32_t maxX = sx;

  struct Span {
    std::int32_t y;
    std::int32_t x0;
    std::int32_t x1;
  };
  std::vector<Span> stack;
  stack.reserve(4096);
  stack.push_back(Span{sy, sx, sx});
  std::uint32_t step = 0;

  while (!stack.empty()) {
    if (reader.job() != nullptr && (++step & 63U) == 0U && reader.job()->cancelled()) {
      return RectI{sy, sy + 1, sx, sx + 1};
    }
    const Span cur = stack.back();
    stack.pop_back();
    const std::int32_t y = cur.y;
    const std::int32_t bty = y / ts;
    std::int32_t x = cur.x0;
    while (x <= cur.x1) {
      SeedTileMask* blk = getTile(x / ts, bty);
      if (blk == nullptr) {
        return RectI{sy, sy + 1, sx, sx + 1};
      }
      const std::size_t rowOff =
          static_cast<std::size_t>(y - blk->ty) * static_cast<std::size_t>(blk->tw);
      std::uint8_t* visRow = blk->vis.data() + rowOff;
      const std::int32_t blkEnd = std::min(cur.x1, blk->tx + blk->tw - 1);
      std::int32_t lxLocal = x - blk->tx;
      const std::int32_t endLocal = blkEnd - blk->tx;
      while (lxLocal <= endLocal && visRow[lxLocal] != 2) {
        ++lxLocal;
      }
      if (lxLocal > endLocal) {
        x = blkEnd + 1;
        continue;
      }
      // Extend left across tile boundaries (unvisited eq has value == 2)
      std::int32_t lx = blk->tx + lxLocal;
      while (lx > 0) {
        const std::int32_t nx = lx - 1;
        SeedTileMask* lb = getTile(nx / ts, bty);
        if (lb == nullptr) return RectI{sy, sy + 1, sx, sx + 1};
        const std::size_t lOff =
            static_cast<std::size_t>(y - lb->ty) * static_cast<std::size_t>(lb->tw);
        const std::uint8_t* lVis = lb->vis.data() + lOff;
        std::int32_t p = nx - lb->tx;
        while (p >= 0 && lVis[p] == 2) --p;
        const std::int32_t newLx = lb->tx + p + 1;
        if (newLx == lx) break;
        lx = newLx;
        if (p >= 0) break;
      }
      // Extend right across tile boundaries
      std::int32_t rx = blk->tx + lxLocal;
      while (rx + 1 < width) {
        const std::int32_t nx = rx + 1;
        SeedTileMask* rb = getTile(nx / ts, bty);
        if (rb == nullptr) return RectI{sy, sy + 1, sx, sx + 1};
        const std::size_t rOff =
            static_cast<std::size_t>(y - rb->ty) * static_cast<std::size_t>(rb->tw);
        const std::uint8_t* rVis = rb->vis.data() + rOff;
        std::int32_t p = nx - rb->tx;
#if defined(__AVX2__)
        const __m256i vTwo = _mm256_set1_epi8(2);
        while (p + 32 <= rb->tw) {
          const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rVis + p));
          const std::uint32_t m =
              ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vTwo)));
          if (m == 0U) {
            p += 32;
          } else {
            p += static_cast<std::int32_t>(std::countr_zero(m));
            break;
          }
        }
#endif
        while (p < rb->tw && rVis[p] == 2) ++p;
        const std::int32_t newRx = rb->tx + p - 1;
        if (newRx == rx) break;
        rx = newRx;
        if (p < rb->tw) break;
      }
      // Mark [lx..rx] visited across tile boundaries (3 = eq|visited)
      for (std::int32_t mx = lx; mx <= rx;) {
        SeedTileMask* mb = getTile(mx / ts, bty);
        if (mb == nullptr) return RectI{sy, sy + 1, sx, sx + 1};
        const std::int32_t segEnd = std::min(rx + 1, mb->tx + mb->tw);
        std::uint8_t* mVis =
            mb->vis.data() +
            static_cast<std::size_t>(y - mb->ty) * static_cast<std::size_t>(mb->tw);
        std::memset(mVis + (mx - mb->tx), 3, static_cast<std::size_t>(segEnd - mx));
        mx = segEnd;
      }
      minY = std::min(minY, y);
      maxY = std::max(maxY, y);
      minX = std::min(minX, lx);
      maxX = std::max(maxX, rx);
      if (y > 0) stack.push_back(Span{y - 1, lx, rx});
      if (y + 1 < height) stack.push_back(Span{y + 1, lx, rx});
      x = rx + 1;
    }
  }
  return RectI{minY, maxY + 1, minX, maxX + 1};
}

struct BoxProbe {
  std::int32_t minY = 0;
  std::int32_t maxY = -1;
  std::int32_t minX = 0;
  std::int32_t maxX = -1;
  bool hitTop = false;
  bool hitBot = false;
  bool hitLeft = false;
  bool hitRight = false;
};

BoxProbe probeOpenExtent(const ActiveBoxData& box, std::int32_t width,
                         std::int32_t height) noexcept {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t bh = box.ay1 - box.ay0;
  BoxProbe p{.minY = bh, .maxY = -1, .minX = bw, .maxX = -1};
  const std::int8_t* lfPtr = box.labFlood.data();
#if defined(__AVX2__)
  const __m256i vOne = _mm256_set1_epi8(1);
#endif
  for (std::int32_t y = 0; y < bh; ++y) {
    const std::int8_t* row = lfPtr + (static_cast<std::size_t>(y) * static_cast<std::size_t>(bw));
    std::int32_t rowMinX = bw;
    std::int32_t rowMaxX = -1;
    std::int32_t x = 0;
#if defined(__AVX2__)
    for (; x + 32 <= bw; x += 32) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
      const std::uint32_t m =
          static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vOne)));
      if (m != 0U) {
        const std::int32_t lo = x + static_cast<std::int32_t>(std::countr_zero(m));
        const std::int32_t hi = x + (31 - static_cast<std::int32_t>(std::countl_zero(m)));
        if (lo < rowMinX) rowMinX = lo;
        if (hi > rowMaxX) rowMaxX = hi;
      }
    }
#endif
    for (; x < bw; ++x) {
      if (row[x] == 1) {
        if (x < rowMinX) rowMinX = x;
        if (x > rowMaxX) rowMaxX = x;
      }
    }
    if (rowMaxX >= 0) {
      if (y < p.minY) p.minY = y;
      p.maxY = y;
      if (rowMinX < p.minX) p.minX = rowMinX;
      if (rowMaxX > p.maxX) p.maxX = rowMaxX;
    }
  }
  if (p.maxY >= 0) {
    p.hitTop = box.ay0 > 0 && p.minY < 4;
    p.hitBot = box.ay1 < height && p.maxY >= bh - 4;
    p.hitLeft = box.ax0 > 0 && p.minX < 4;
    p.hitRight = box.ax1 < width && p.maxX >= bw - 4;
  }
  return p;
}

bool expandBoxForProbe(const BoxProbe& p, std::int32_t ts, std::int32_t width, std::int32_t height,
                       std::int32_t& stepX, std::int32_t& stepY, ActiveBoxData& box) noexcept {
  const std::int32_t align = std::min(ts, 32);
  std::int32_t needY0 = std::max(0, ((box.ay0 + p.minY - kBoxMargin) / align) * align);
  std::int32_t needY1 =
      std::min(height, ((box.ay0 + p.maxY + 1 + kBoxMargin + align - 1) / align) * align);
  std::int32_t needX0 = std::max(0, ((box.ax0 + p.minX - kBoxMargin) / align) * align);
  std::int32_t needX1 =
      std::min(width, ((box.ax0 + p.maxX + 1 + kBoxMargin + align - 1) / align) * align);
  needY0 = p.hitTop ? std::min(needY0, std::max(0, box.ay0 - stepY)) : needY0;
  needY1 = p.hitBot ? std::max(needY1, std::min(height, box.ay1 + stepY)) : needY1;
  needX0 = p.hitLeft ? std::min(needX0, std::max(0, box.ax0 - stepX)) : needX0;
  needX1 = p.hitRight ? std::max(needX1, std::min(width, box.ax1 + stepX)) : needX1;
  if (p.hitTop || p.hitBot) {
    stepY = std::min(stepY * 2, height);
  }
  if (p.hitLeft || p.hitRight) {
    stepX = std::min(stepX * 2, width);
  }
  if (needY0 >= box.ay0 && needY1 <= box.ay1 && needX0 >= box.ax0 && needX1 <= box.ax1) {
    return false;
  }
  box.ay0 = std::min(box.ay0, needY0);
  box.ay1 = std::max(box.ay1, needY1);
  box.ax0 = std::min(box.ax0, needX0);
  box.ax1 = std::max(box.ax1, needX1);
  return true;
}

void initEmptyTrace(SmartFillTrace* trace, const ActiveBoxData& box) {
  if (trace == nullptr) {
    return;
  }
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t bh = box.ay1 - box.ay0;
  const std::size_t n = static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh);
  trace->originX = box.ax0;
  trace->originY = box.ay0;
  trace->width = bw;
  trace->height = bh;
  trace->bfsDist.assign(n, SmartFillTrace::kUnreached);
  trace->parentDir.assign(n, static_cast<std::uint8_t>(FloodParentDir::None));
  trace->waveLevel.assign(n, 0);
}

Result<void> finishActiveBoxFlood(const UnmixEnv& env, std::int32_t sx, std::int32_t sy,
                                  const OpenUIResult& uIRes, SmartFillTrace* trace,
                                  ActiveBoxData& box) {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t bh = box.ay1 - box.ay0;
  if (trace != nullptr) {
    trace->originX = box.ax0;
    trace->originY = box.ay0;
    trace->width = bw;
    trace->height = bh;
    const std::int32_t lsx = sx - box.ax0;
    const std::int32_t lsy = sy - box.ay0;
    if (trace->deferBfs) {
      trace->deferredSeedX = lsx;
      trace->deferredSeedY = lsy;
      trace->deferredGap = env.options->gap;
      trace->hasDeferred = true;
    } else {
      if (lsx >= 0 && lsx < bw && lsy >= 0 && lsy < bh && box.lab0[idx2d(lsx, lsy, bw)] == 1) {
        recordInteriorTrace(*trace, box.lab0, box.h8, bw, bh, lsx, lsy);
        box.labFlood = orderedFloodWithUI(box.h8, box.lab0, uIRes.uI, uIRes.pixels, bw, bh, trace,
                                          env.job);
      } else {
        box.lab0 =
            computeRegions(box.h8, bw, bh, lsx, lsy, box.bgO, env.options->gap, trace, env.job);
        if (checkCancelled(env.job)) {
          return cancelledError("during region trace");
        }
        box.labFlood = orderedFlood(box.h8, box.lab0, bw, bh, trace, env.job);
      }
      if (checkCancelled(env.job)) {
        return cancelledError("during ordered flood");
      }
    }
  }
  if (env.counts != nullptr) {
    ++env.counts->orderedFloodCalls;
  }
  box.softCov = computeSoftBrushCoverage(box.h8, box.lab0, box.labFlood, bw, bh);
  return {};
}

Result<void> expandActiveBoxAndFlood(TileLruCache<UnmixedTile>& tileCache, const UnmixEnv& env,
                                     const SeedTileGrid* seedGrid, std::int32_t sx, std::int32_t sy,
                                     SmartFillTrace* trace, ActiveBoxData& box) {
  const std::int32_t ts = std::max(env.options->tileSize, 1);
  std::int32_t stepY = ts;
  std::int32_t stepX = ts;
  while (true) {
    if (checkCancelled(env.job)) {
      return cancelledError("during region discovery");
    }
    const Result<void> ok = assembleBox(tileCache, env, seedGrid, box);
    if (!ok.ok()) {
      return ok.error();
    }
    const std::int32_t bw = box.ax1 - box.ax0;
    const std::int32_t bh = box.ay1 - box.ay0;
    box.lab0 = computeRegions(box.h8, bw, bh, sx - box.ax0, sy - box.ay0, box.bgO, env.options->gap,
                              nullptr, env.job);
    if (checkCancelled(env.job)) {
      return cancelledError("during region discovery");
    }
    if (std::none_of(box.lab0.begin(), box.lab0.end(), [](std::int8_t v) { return v == 1; })) {
      box.labFlood = box.lab0;
      initEmptyTrace(trace, box);
      return {};
    }
    const OpenUIResult uIRes = discoverOpenUIWithList(box.h8, box.lab0, bw, bh, env.job);
    if (checkCancelled(env.job)) {
      return cancelledError("during open-extent probe");
    }
    box.labFlood = orderedFloodWithUI(box.h8, box.lab0, uIRes.uI, uIRes.pixels, bw, bh, nullptr,
                                      env.job);
    if (checkCancelled(env.job)) {
      return cancelledError("during ordered flood probe");
    }
    const BoxProbe probe = probeOpenExtent(box, env.width, env.height);
    if (!expandBoxForProbe(probe, ts, env.width, env.height, stepX, stepY, box)) {
      return finishActiveBoxFlood(env, sx, sy, uIRes, trace, box);
    }
  }
}

Result<ActiveBoxData> discoverActiveBoxAndFlood(TileLruCache<UnmixedTile>& tileCache,
                                                const UnmixEnv& env, std::int32_t sx,
                                                std::int32_t sy, SmartFillTrace* trace) {
  std::optional<Error> readErr;
  SeedTileGrid seedGrid;
  const bool keepPathAH8 = isPathADirectEnv(env);
  const RectI initBbox =
      initialRawSeedBbox(*env.reader, env.width, env.height, sx, sy, env.seedPx, env.options->mode,
                         keepPathAH8, seedGrid, readErr);
  if (readErr.has_value()) {
    return *readErr;
  }
  if (checkCancelled(env.job)) {
    return cancelledError("during seed flood");
  }
  const std::int32_t ts = std::max(env.options->tileSize, 1);
  const std::int32_t align = std::min(ts, 32);
  // Add up to +32px headroom over kBoxMargin clamped to the kBoxMargin tile envelope so we avoid
  // redundant Stage 2 re-runs on AA fringes WITHOUT ever reading an extra source tile!
  const std::int32_t envY0 = std::max(0, ((initBbox.y0 - kBoxMargin) / ts) * ts);
  const std::int32_t envY1 =
      std::min(env.height, ((initBbox.y1 + kBoxMargin + ts - 1) / ts) * ts);
  const std::int32_t envX0 = std::max(0, ((initBbox.x0 - kBoxMargin) / ts) * ts);
  const std::int32_t envX1 =
      std::min(env.width, ((initBbox.x1 + kBoxMargin + ts - 1) / ts) * ts);
  const std::int32_t initPad = kBoxMargin + 32;
  ActiveBoxData box;
  box.ay0 = std::max(envY0, ((initBbox.y0 - initPad) / align) * align);
  box.ay1 = std::min(envY1, ((initBbox.y1 + initPad + align - 1) / align) * align);
  box.ax0 = std::max(envX0, ((initBbox.x0 - initPad) / align) * align);
  box.ax1 = std::min(envX1, ((initBbox.x1 + initPad + align - 1) / align) * align);
  const Result<void> ok = expandActiveBoxAndFlood(
      tileCache, env, keepPathAH8 ? &seedGrid : nullptr, sx, sy, trace, box);
  if (!ok.ok()) {
    return ok.error();
  }
  return box;
}

void copyBoxSubBuffers(const ActiveBoxData& box, std::int32_t py0, std::int32_t py1,
                       std::int32_t px0, std::int32_t px1, std::vector<std::uint8_t>& subH8,
                       std::vector<std::int8_t>& subLab0, std::vector<std::int8_t>& subLabFl) {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t pw = px1 - px0;
  const std::int32_t ph = py1 - py0;
  const std::size_t pn = static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph);
  subH8.resize(pn);
  subLab0.resize(pn);
  subLabFl.resize(pn);
  const std::size_t rowBytes = static_cast<std::size_t>(pw);
  for (std::int32_t y = 0; y < ph; ++y) {
    const std::size_t src = idx2d(px0 - box.ax0, (py0 - box.ay0) + y, bw);
    const std::size_t dst = static_cast<std::size_t>(y) * rowBytes;
    std::memcpy(subH8.data() + dst, box.h8.data() + src, rowBytes);
    std::memcpy(subLab0.data() + dst, box.lab0.data() + src, rowBytes);
    std::memcpy(subLabFl.data() + dst, box.labFlood.data() + src, rowBytes);
  }
}

bool boxCoreHasLabel(const ActiveBoxData& box, std::int32_t tx, std::int32_t ty, std::int32_t x1,
                     std::int32_t y1, std::int8_t label) noexcept {
  const std::int32_t cy0 = std::max(ty, box.ay0);
  const std::int32_t cy1 = std::min(y1, box.ay1);
  const std::int32_t cx0 = std::max(tx, box.ax0);
  const std::int32_t cx1 = std::min(x1, box.ax1);
  if (cx0 >= cx1 || cy0 >= cy1) {
    return false;
  }
  const std::int32_t bw = box.ax1 - box.ax0;
  for (std::int32_t y = cy0; y < cy1; ++y) {
    for (std::int32_t x = cx0; x < cx1; ++x) {
      if (box.lab0[idx2d(x - box.ax0, y - box.ay0, bw)] == label) {
        return true;
      }
    }
  }
  return false;
}

bool boxCoreAllLabel(const ActiveBoxData& box, std::int32_t tx, std::int32_t ty, std::int32_t x1,
                     std::int32_t y1, std::int8_t label) noexcept {
  if (tx < box.ax0 || x1 > box.ax1 || ty < box.ay0 || y1 > box.ay1) {
    return false;
  }
  const std::int32_t bw = box.ax1 - box.ax0;
  for (std::int32_t y = ty; y < y1; ++y) {
    for (std::int32_t x = tx; x < x1; ++x) {
      if (box.lab0[idx2d(x - box.ax0, y - box.ay0, bw)] != label) {
        return false;
      }
    }
  }
  return true;
}

bool expandOwnedSectionRect(const Section& s, std::int32_t px0, std::int32_t py0, std::int32_t tx,
                            std::int32_t ty, std::int32_t x1, std::int32_t y1, RectI& r) noexcept {
  const std::int32_t gLine = s.line + (s.row ? py0 : px0);
  const std::int32_t gLo = s.lo + (s.row ? px0 : py0);
  const std::int32_t gHi = s.hi + (s.row ? px0 : py0);
  const std::int32_t ownY = s.row ? gLine : gLo;
  const std::int32_t ownX = s.row ? gLo : gLine;
  if (ownY < ty || ownY >= y1 || ownX < tx || ownX >= x1) {
    return false;
  }
  r.y0 = std::min(r.y0, s.row ? gLine : gLo);
  r.y1 = std::max(r.y1, (s.row ? gLine : gHi) + 1);
  r.x0 = std::min(r.x0, s.row ? gLo : gLine);
  r.x1 = std::max(r.x1, (s.row ? gHi : gLine) + 1);
  return true;
}

std::optional<RectI> ownedSectionsBbox(std::span<const Section> secs, std::int32_t px0,
                                       std::int32_t py0, std::int32_t tx, std::int32_t ty,
                                       std::int32_t x1, std::int32_t y1, std::int32_t width,
                                       std::int32_t height) noexcept {
  RectI r{.y0 = height, .y1 = 0, .x0 = width, .x1 = 0};
  bool anyOwned = false;
  for (const Section& s : secs) {
    if (expandOwnedSectionRect(s, px0, py0, tx, ty, x1, y1, r)) {
      anyOwned = true;
    }
  }
  return anyOwned ? std::optional<RectI>(r) : std::nullopt;
}

Result<void> extractStrengthForTile(const UnmixEnv& env, const ActiveBoxData& box, std::int32_t tx,
                                    std::int32_t ty, std::int32_t x1, std::int32_t y1,
                                    std::vector<std::uint8_t>& subH8,
                                    std::vector<std::int8_t>& subLab0,
                                    std::vector<std::int8_t>& subLabFl,
                                    std::vector<StrengthRecord>& allRecs) {
  if (checkCancelled(env.job)) {
    return cancelledError("during strength extraction");
  }
  if (!boxCoreHasLabel(box, tx, ty, x1, y1, 0)) {
    return {};
  }
  const std::int32_t py0 = std::max(box.ay0, ty - kCovHalo);
  const std::int32_t py1 = std::min(box.ay1, y1 + kCovHalo);
  const std::int32_t px0 = std::max(box.ax0, tx - kCovHalo);
  const std::int32_t px1 = std::min(box.ax1, x1 + kCovHalo);
  copyBoxSubBuffers(box, py0, py1, px0, px1, subH8, subLab0, subLabFl);
  const CanvasEdges edges{
      .top = py0 == 0, .bottom = py1 == env.height, .left = px0 == 0, .right = px1 == env.width};
  const CoverageStage3Result st3 =
      computeCoverageStage3(subH8, subLab0, subLabFl, px1 - px0, py1 - py0, edges);
  const auto owned = ownedSectionsBbox(st3.secs, px0, py0, tx, ty, x1, y1, env.width, env.height);
  if (!owned.has_value()) {
    return {};
  }
  const std::int32_t iy0 = std::max(0, owned->y0 - env.h1);
  const std::int32_t iy1 = std::min(env.height, owned->y1 + env.h1);
  const std::int32_t ix0 = std::max(0, owned->x0 - env.h1);
  const std::int32_t ix1 = std::min(env.width, owned->x1 + env.h1);
  Result<ImageRgba8> crop = env.reader->readWindow(ix0, iy0, ix1, iy1);
  if (!crop.ok()) {
    return crop.error();
  }
  const std::int32_t cw = ix1 - ix0;
  std::vector<std::uint8_t> cMask(
      static_cast<std::size_t>(cw) * static_cast<std::size_t>(iy1 - iy0), 0);
  for (std::int32_t y = owned->y0; y < owned->y1; ++y) {
    for (std::int32_t x = owned->x0; x < owned->x1; ++x) {
      cMask[idx2d(x - ix0, y - iy0, cw)] = 1;
    }
  }
  const UnmixResult cropUm = unmixTile(viewOf(crop.value()), env.seedPx, env.options->mode, {},
                                       cMask, true, {}, env.options->tolerance);
  if (!cropUm.info.has_value()) {
    return {};
  }
  const TileCoreBox coreBox{.py0 = py0,
                            .px0 = px0,
                            .coreY0 = ty,
                            .coreY1 = y1,
                            .coreX0 = tx,
                            .coreX1 = x1,
                            .infoY0 = iy0,
                            .infoX0 = ix0};
  std::vector<StrengthRecord> recs = extractStrengthRecordsTile(st3.secs, *cropUm.info, coreBox);
  allRecs.insert(allRecs.end(), std::make_move_iterator(recs.begin()),
                 std::make_move_iterator(recs.end()));
  return {};
}

Result<std::vector<FoundStrength>> solveTiledStrength(const UnmixEnv& env, const ActiveBoxData& box,
                                                      const RectI& actBox) {
  const std::int32_t ts = std::max(env.options->tileSize, 1);
  std::vector<StrengthRecord> allRecs;
  if (env.job != nullptr) {
    std::vector<std::uint8_t> subH8;
    std::vector<std::int8_t> subLab0;
    std::vector<std::int8_t> subLabFl;
    for (std::int32_t ty = actBox.y0; ty < actBox.y1; ty += ts) {
      const std::int32_t y1 = std::min(ty + ts, env.height);
      for (std::int32_t tx = actBox.x0; tx < actBox.x1; tx += ts) {
        const Result<void> ok = extractStrengthForTile(env, box, tx, ty, std::min(tx + ts, env.width),
                                                       y1, subH8, subLab0, subLabFl, allRecs);
        if (!ok.ok()) {
          return ok.error();
        }
      }
    }
    if (checkCancelled(env.job)) {
      return cancelledError("before strength solve");
    }
    const Vec3d seedRgb{.x = static_cast<double>(env.seedPx.r),
                        .y = static_cast<double>(env.seedPx.g),
                        .z = static_cast<double>(env.seedPx.b)};
    return solveStrengthFromRecords(std::move(allRecs), seedRgb);
  }

  // Parallel Path D strength extraction (2-phase: parallel Stage 3 -> main-thread crop reads -> parallel unmix!)
  struct StrTile {
    std::int32_t tx = 0, ty = 0, x1 = 0, y1 = 0;
    std::int32_t px0 = 0, py0 = 0;
    std::vector<Section> secs;
    std::optional<RectI> owned;
    std::int32_t ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    ImageRgba8 crop;
    std::vector<StrengthRecord> recs;
  };
  std::vector<StrTile> tiles;
  for (std::int32_t ty = actBox.y0; ty < actBox.y1; ty += ts) {
    const std::int32_t y1 = std::min(ty + ts, env.height);
    for (std::int32_t tx = actBox.x0; tx < actBox.x1; tx += ts) {
      const std::int32_t x1 = std::min(tx + ts, env.width);
      if (boxCoreHasLabel(box, tx, ty, x1, y1, 0)) {
        tiles.push_back(StrTile{.tx = tx, .ty = ty, .x1 = x1, .y1 = y1});
      }
    }
  }
  if (!tiles.empty()) {
    const std::size_t maxWorkers =
        std::min<std::size_t>(std::max<std::size_t>(1, std::thread::hardware_concurrency()), 12);
    const std::size_t nThreads = std::min(tiles.size(), maxWorkers);
    ScopedStage3ScratchPool scratchPool(nThreads);
    // Phase 1: parallel Stage 3 section extraction
    runParallelWork(tiles.size(), nThreads, [&](std::size_t ti, std::size_t slot) {
      StrTile& t = tiles[ti];
      Stage3Scratch& sc = scratchPool.scratches[slot];
      const std::int32_t py0 = std::max(box.ay0, t.ty - kCovHalo);
      const std::int32_t py1 = std::min(box.ay1, t.y1 + kCovHalo);
      const std::int32_t px0 = std::max(box.ax0, t.tx - kCovHalo);
      const std::int32_t px1 = std::min(box.ax1, t.x1 + kCovHalo);
      copyBoxSubBuffers(box, py0, py1, px0, px1, sc.subH8, sc.subLab0, sc.subLabFl);
      const CanvasEdges edges{.top = py0 == 0,
                              .bottom = py1 == env.height,
                              .left = px0 == 0,
                              .right = px1 == env.width};
      computeCoverageStage3Into(sc.subH8, sc.subLab0, sc.subLabFl, px1 - px0, py1 - py0, edges, sc,
                                true);
      t.px0 = px0;
      t.py0 = py0;
      t.owned = ownedSectionsBbox(sc.okSecs, px0, py0, t.tx, t.ty, t.x1, t.y1, env.width, env.height);
      if (t.owned.has_value()) {
        t.secs = std::move(sc.okSecs);
      }
    });
    // Phase 2: main-thread tile reads for owned crops, batched to respect cache bounds
    std::vector<std::size_t> activeIdx;
    activeIdx.reserve(tiles.size());
    for (std::size_t ti = 0; ti < tiles.size(); ++ti) {
      if (tiles[ti].owned.has_value()) {
        activeIdx.push_back(ti);
      }
    }
    constexpr std::size_t kCropBatch = 12;
    for (std::size_t start = 0; start < activeIdx.size(); start += kCropBatch) {
      const std::size_t end = std::min(start + kCropBatch, activeIdx.size());
      for (std::size_t k = start; k < end; ++k) {
        StrTile& t = tiles[activeIdx[k]];
        t.iy0 = std::max(0, t.owned->y0 - env.h1);
        t.iy1 = std::min(env.height, t.owned->y1 + env.h1);
        t.ix0 = std::max(0, t.owned->x0 - env.h1);
        t.ix1 = std::min(env.width, t.owned->x1 + env.h1);
        Result<ImageRgba8> crop = env.reader->readWindow(t.ix0, t.iy0, t.ix1, t.iy1);
        if (!crop.ok()) {
          return crop.error();
        }
        t.crop = std::move(crop).value();
      }
      runParallelWork(end - start, maxWorkers, [&](std::size_t rel, std::size_t) {
        StrTile& t = tiles[activeIdx[start + rel]];
        const std::int32_t cw = t.ix1 - t.ix0;
        const std::int32_t ch = t.iy1 - t.iy0;
        std::vector<std::uint8_t> cMask(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch),
                                        0);
        for (std::int32_t y = t.owned->y0; y < t.owned->y1; ++y) {
          std::memset(cMask.data() + idx2d(t.owned->x0 - t.ix0, y - t.iy0, cw), 1,
                      static_cast<std::size_t>(t.owned->x1 - t.owned->x0));
        }
        const UnmixResult cropUm = unmixTile(viewOf(t.crop), env.seedPx, env.options->mode, {},
                                             cMask, true, {}, env.options->tolerance);
        t.crop = ImageRgba8{};
        if (!cropUm.info.has_value()) {
          return;
        }
        const TileCoreBox coreBox{.py0 = t.py0,
                                  .px0 = t.px0,
                                  .coreY0 = t.ty,
                                  .coreY1 = t.y1,
                                  .coreX0 = t.tx,
                                  .coreX1 = t.x1,
                                  .infoY0 = t.iy0,
                                  .infoX0 = t.ix0};
        t.recs = extractStrengthRecordsTile(t.secs, *cropUm.info, coreBox);
      });
      for (std::size_t k = start; k < end; ++k) {
        StrTile& t = tiles[activeIdx[k]];
        allRecs.insert(allRecs.end(), std::make_move_iterator(t.recs.begin()),
                       std::make_move_iterator(t.recs.end()));
      }
    }
  }
  const Vec3d seedRgb{.x = static_cast<double>(env.seedPx.r),
                      .y = static_cast<double>(env.seedPx.g),
                      .z = static_cast<double>(env.seedPx.b)};
  return solveStrengthFromRecords(std::move(allRecs), seedRgb);
}

std::optional<RectI> computeActiveTileBounds(const ActiveBoxData& box, std::int32_t ts,
                                             std::int32_t w, std::int32_t h) noexcept {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t bh = box.ay1 - box.ay0;
  std::int32_t fMinY = bh;
  std::int32_t fMaxY = -1;
  std::int32_t fMinX = bw;
  std::int32_t fMaxX = -1;
  const std::int8_t* lfPtr = box.labFlood.data();
#if defined(__AVX2__)
  const __m256i vOne = _mm256_set1_epi8(1);
#endif
  for (std::int32_t y = 0; y < bh; ++y) {
    const std::int8_t* row = lfPtr + (static_cast<std::size_t>(y) * static_cast<std::size_t>(bw));
    std::int32_t rowMinX = bw;
    std::int32_t rowMaxX = -1;
    std::int32_t x = 0;
#if defined(__AVX2__)
    for (; x + 32 <= bw; x += 32) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
      const std::uint32_t m =
          static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vOne)));
      if (m != 0U) {
        const std::int32_t lo = x + static_cast<std::int32_t>(std::countr_zero(m));
        const std::int32_t hi = x + (31 - static_cast<std::int32_t>(std::countl_zero(m)));
        if (lo < rowMinX) rowMinX = lo;
        if (hi > rowMaxX) rowMaxX = hi;
      }
    }
#endif
    for (; x < bw; ++x) {
      if (row[x] == 1) {
        if (x < rowMinX) rowMinX = x;
        if (x > rowMaxX) rowMaxX = x;
      }
    }
    if (rowMaxX >= 0) {
      if (y < fMinY) fMinY = y;
      fMaxY = y;
      if (rowMinX < fMinX) fMinX = rowMinX;
      if (rowMaxX > fMaxX) fMaxX = rowMaxX;
    }
  }
  if (!box.softCov.empty()) {
    const std::int32_t sx0 = box.softCov.x0;
    const std::int32_t sy0 = box.softCov.y0;
    const std::int32_t sx1 = sx0 + box.softCov.w - 1;
    const std::int32_t sy1 = sy0 + box.softCov.h - 1;
    if (sy0 < fMinY) fMinY = sy0;
    if (sy1 > fMaxY) fMaxY = sy1;
    if (sx0 < fMinX) fMinX = sx0;
    if (sx1 > fMaxX) fMaxX = sx1;
  }
  if (fMaxY < 0) {
    return std::nullopt;
  }
  const std::int32_t actPad = kMaxPinchSteps + 2;
  return RectI{.y0 = std::max(0, ((box.ay0 + fMinY - actPad) / ts) * ts),
               .y1 = std::min(h, ((box.ay0 + fMaxY + 1 + actPad + ts - 1) / ts) * ts),
               .x0 = std::max(0, ((box.ax0 + fMinX - actPad) / ts) * ts),
               .x1 = std::min(w, ((box.ax0 + fMaxX + 1 + actPad + ts - 1) / ts) * ts)};
}

Result<Rgba8> readTargetSeedPixel(SmartTileSource& source, std::int32_t sx, std::int32_t sy,
                                  std::int32_t ts, std::int32_t w, std::int32_t h,
                                  SmartFillMode mode, const JobContext* job) {
  if (mode != SmartFillMode::Below) {
    return Rgba8{0, 0, 0, 0};
  }
  if (checkCancelled(job)) {
    return cancelledError("before reading target seed");
  }
  const std::int32_t stx = (sx / ts) * ts;
  const std::int32_t sty = (sy / ts) * ts;
  Result<std::optional<ImageRgba8>> stTile =
      source.readTargetTile(stx, sty, std::min(stx + ts, w) - stx, std::min(sty + ts, h) - sty);
  if (!stTile.ok()) {
    return stTile.error();
  }
  if (const auto& opt = stTile.value(); opt.has_value()) {
    return opt->at(sx - stx, sy - sty);
  }
  return Rgba8{0, 0, 0, 0};
}

std::vector<double> computeActiveTileCoverage(const ActiveBoxData& box, std::int32_t tx,
                                              std::int32_t ty, std::int32_t x1, std::int32_t y1,
                                              std::int32_t w, std::int32_t h,
                                              Stage3Scratch& scratch, SmartFillCounts* counts) {
  const std::int32_t tw = x1 - tx;
  const std::int32_t th = y1 - ty;
  const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
  if (boxCoreAllLabel(box, tx, ty, x1, y1, 1)) {
    return std::vector<double>(tn, 1.0);
  }
  // Exact Stage 3 bypass for tiles whose lab0==0 && h8<255 pixels are 100% covered by softCov:
  // finalizeStage3Coverage forces lab0==1->1.0, lab0==2->0.0, h8==255->0.0, and
  // applySoftBrushCoverageToTile overwrites every pixel where softCov>=0.0f.
  if (!box.softCov.empty()) {
    const std::int32_t bw = box.ax1 - box.ax0;
    const std::int32_t sx0 = box.ax0 + box.softCov.x0;
    const std::int32_t sy0 = box.ay0 + box.softCov.y0;
    const std::int32_t sx1 = sx0 + box.softCov.w;
    const std::int32_t sy1 = sy0 + box.softCov.h;
    const std::int32_t cy0 = std::max(ty, box.ay0);
    const std::int32_t cy1 = std::min(y1, box.ay1);
    const std::int32_t cx0 = std::max(tx, box.ax0);
    const std::int32_t cx1 = std::min(x1, box.ax1);
    bool allCoveredBySoft = true;
    for (std::int32_t y = cy0; y < cy1 && allCoveredBySoft; ++y) {
      const std::size_t bRow = idx2d(cx0 - box.ax0, y - box.ay0, bw);
      const std::int8_t* l0R = box.lab0.data() + bRow;
      const std::uint8_t* hR = box.h8.data() + bRow;
      const bool inSoftY = (y >= sy0 && y < sy1);
      const float* scR = inSoftY ? (box.softCov.cov.data() +
                                    static_cast<std::size_t>(y - sy0) *
                                        static_cast<std::size_t>(box.softCov.w))
                                 : nullptr;
      for (std::int32_t x = cx0; x < cx1; ++x) {
        const std::int32_t lx = x - cx0;
        if (l0R[lx] == 0 && hR[lx] < 255) {
          if (!inSoftY || x < sx0 || x >= sx1 || scR[x - sx0] < 0.0f) {
            allCoveredBySoft = false;
            break;
          }
        }
      }
    }
    if (allCoveredBySoft) {
      std::vector<double> tileCov(tn, 0.0);
      for (std::int32_t y = cy0; y < cy1; ++y) {
        const std::size_t bRow = idx2d(cx0 - box.ax0, y - box.ay0, bw);
        const std::int8_t* l0R = box.lab0.data() + bRow;
        const std::uint8_t* hR = box.h8.data() + bRow;
        double* dstR = tileCov.data() + idx2d(cx0 - tx, y - ty, tw);
        for (std::int32_t x = cx0; x < cx1; ++x) {
          const std::int32_t lx = x - cx0;
          if (l0R[lx] == 1 && hR[lx] < 255) {
            dstR[lx] = 1.0;
          }
        }
      }
      applySoftBrushCoverageToTile(tileCov, box.softCov, box.ax0, box.ay0, tx, ty, tw, th);
      return tileCov;
    }
  }
  if (counts != nullptr) {
    ++counts->stage3Tiles;
  }
  const std::int32_t winY0 = std::max(box.ay0, ty - kCovHalo);
  const std::int32_t winY1 = std::min(box.ay1, y1 + kCovHalo);
  const std::int32_t winX0 = std::max(box.ax0, tx - kCovHalo);
  const std::int32_t winX1 = std::min(box.ax1, x1 + kCovHalo);
  if (winX0 >= winX1 || winY0 >= winY1) {
    std::vector<double> tileCov(tn, 0.0);
    applySoftBrushCoverageToTile(tileCov, box.softCov, box.ax0, box.ay0, tx, ty, tw, th);
    return tileCov;
  }

  // Pre-crop labFlood bounds directly inside box (eliminates runCroppedStage3's extra copy/alloc!)
  const std::int32_t bw = box.ax1 - box.ax0;
  std::int32_t fMinY = winY1;
  std::int32_t fMaxY = winY0 - 1;
  std::int32_t fMinX = winX1;
  std::int32_t fMaxX = winX0 - 1;
  bool allLab0One = true;
  const std::int8_t* lfPtr = box.labFlood.data();
  const std::int8_t* l0Ptr = box.lab0.data();
  for (std::int32_t y = winY0; y < winY1; ++y) {
    const std::size_t rowBase = idx2d(winX0 - box.ax0, y - box.ay0, bw);
    const std::int8_t* lfRow = lfPtr + rowBase;
    const std::int8_t* l0Row = l0Ptr + rowBase;
    const std::int32_t len = winX1 - winX0;
    for (std::int32_t x = 0; x < len; ++x) {
      if (l0Row[x] != 1) allLab0One = false;
      if (lfRow[x] == 1) {
        if (y < fMinY) fMinY = y;
        fMaxY = y;
        const std::int32_t gx = winX0 + x;
        if (gx < fMinX) fMinX = gx;
        if (gx > fMaxX) fMaxX = gx;
      }
    }
  }
  if (fMaxY < winY0) {
    std::vector<double> tileCov(tn, 0.0);
    applySoftBrushCoverageToTile(tileCov, box.softCov, box.ax0, box.ay0, tx, ty, tw, th);
    return tileCov;
  }
  if (allLab0One) {
    return std::vector<double>(tn, 1.0);
  }
  const std::int32_t py0 = std::max(winY0, fMinY - kCovHalo);
  const std::int32_t py1 = std::min(winY1, fMaxY + kCovHalo + 1);
  const std::int32_t px0 = std::max(winX0, fMinX - kCovHalo);
  const std::int32_t px1 = std::min(winX1, fMaxX + kCovHalo + 1);

  copyBoxSubBuffers(box, py0, py1, px0, px1, scratch.subH8, scratch.subLab0, scratch.subLabFl);
  const CanvasEdges edges{.top = py0 == 0, .bottom = py1 == h, .left = px0 == 0, .right = px1 == w};
  const std::int32_t pw = px1 - px0;
  const std::int32_t ph = py1 - py0;
  computeCoverageStage3Into(scratch.subH8, scratch.subLab0, scratch.subLabFl, pw, ph, edges,
                            scratch, false);

  std::vector<double> tileCov(tn, 0.0);
  const std::int32_t ovY0 = std::max(ty, py0);
  const std::int32_t ovY1 = std::min(y1, py1);
  const std::int32_t ovX0 = std::max(tx, px0);
  const std::int32_t ovX1 = std::min(x1, px1);
  if (ovX0 < ovX1 && ovY0 < ovY1) {
    const std::size_t rowBytes = static_cast<std::size_t>(ovX1 - ovX0) * sizeof(double);
    for (std::int32_t y = ovY0; y < ovY1; ++y) {
      std::memcpy(tileCov.data() + idx2d(ovX0 - tx, y - ty, tw),
                  scratch.cov.data() + idx2d(ovX0 - px0, y - py0, pw), rowBytes);
    }
  }
  applySoftBrushCoverageToTile(tileCov, box.softCov, box.ax0, box.ay0, tx, ty, tw, th);
  return tileCov;
}

inline bool overrideTileHasSubpixelEdge(const std::vector<std::uint8_t>* ov) noexcept {
  if (ov == nullptr) {
    return false;
  }
  for (std::uint8_t v : *ov) {
    if (v >= 3) {
      return true;
    }
  }
  return false;
}

void applyDamEdgeCoverageToTile(std::vector<double>& tileCov, const ActiveBoxData& box,
                                const std::vector<std::uint8_t>* ov,
                                const std::vector<std::uint8_t>* bound, const ImageRgba8* inTile,
                                const UnmixedTile* ut, bool pathADirect, std::int32_t tx,
                                std::int32_t ty, std::int32_t tw, std::int32_t th) noexcept {
  const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
  if (ov == nullptr || ov->size() < tn || tileCov.size() < tn) {
    return;
  }
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t bh = box.ay1 - box.ay0;
  if (bw <= 0 || bh <= 0 ||
      box.labFlood.size() < static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh)) {
    return;
  }
  const std::int8_t* lfPtr = box.labFlood.data();
  const std::uint8_t* ovPtr = ov->data();
  const std::uint8_t* bPtr = (bound != nullptr && bound->size() >= tn) ? bound->data() : nullptr;

  auto isFilledGlobal = [&](std::int32_t gx, std::int32_t gy) noexcept -> bool {
    const std::int32_t bx = gx - box.ax0;
    const std::int32_t by = gy - box.ay0;
    if (bx < 0 || bx >= bw || by < 0 || by >= bh) {
      return false;
    }
    return lfPtr[idx2d(bx, by, bw)] == 1;
  };
  auto isEdgeLocal = [&](std::int32_t lx, std::int32_t ly) noexcept -> bool {
    if (lx < 0 || lx >= tw || ly < 0 || ly >= th) {
      return false;
    }
    return ovPtr[idx2d(lx, ly, tw)] >= 3;
  };

  for (std::int32_t y = 0; y < th; ++y) {
    const std::int32_t gy = ty + y;
    const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
    for (std::int32_t x = 0; x < tw; ++x) {
      const std::size_t i = rowOff + static_cast<std::size_t>(x);
      const std::uint8_t mode = ovPtr[i];
      if (mode < 3) {
        continue;
      }
      if (bPtr != nullptr && bPtr[i] == 0) {
        continue;
      }
      bool isOpenOrig = true;
      if (pathADirect) {
        if (inTile != nullptr && i < inTile->pixels.size()) {
          const std::uint8_t origA = inTile->pixels[i].a;
          if (origA == 255) {
            continue;
          }
          isOpenOrig = (origA == 0);
        }
      } else if (ut != nullptr && i < ut->wF.size()) {
        if (ut->wF[i] <= 0.0) {
          continue;
        }
        isOpenOrig = (i >= ut->aInkF.size() || ut->aInkF[i] <= 0.01);
      }

      const std::int32_t gx = tx + x;
      bool touchesFilled = isFilledGlobal(gx - 1, gy) || isFilledGlobal(gx + 1, gy) ||
                           isFilledGlobal(gx, gy - 1) || isFilledGlobal(gx, gy + 1);
      if (!touchesFilled && isOpenOrig) {
        constexpr std::int32_t kDx[4] = {-1, 1, -1, 1};
        constexpr std::int32_t kDy[4] = {-1, -1, 1, 1};
        for (int d = 0; d < 4; ++d) {
          if (isFilledGlobal(gx + kDx[d], gy + kDy[d])) {
            const bool c1 = isEdgeLocal(x + kDx[d], y) || (x + kDx[d] < 0 || x + kDx[d] >= tw);
            const bool c2 = isEdgeLocal(x, y + kDy[d]) || (y + kDy[d] < 0 || y + kDy[d] >= th);
            if (c1 || c2) {
              touchesFilled = true;
              break;
            }
          }
        }
      }
      if (!touchesFilled) {
        continue;
      }

      const double frac = std::clamp(static_cast<double>(mode - 2) / 253.0, 0.0, 1.0);
      if (frac > tileCov[i]) {
        tileCov[i] = frac;
      }
    }
  }
}

Result<void> compositeAndWriteActiveTile(
    SmartTileSource& source, SmartTileSink& sink, TileLruCache<UnmixedTile>& tileCache,
    const UnmixEnv& env, const ActiveBoxData& box, std::int32_t tx, std::int32_t ty,
    std::int32_t x1, std::int32_t y1, const CompositeParams& cp, Stage3Scratch& scratch) {
  const std::int32_t tw = x1 - tx;
  const std::int32_t th = y1 - ty;
  Result<std::optional<ImageRgba8>> tgtTile = source.readTargetTile(tx, ty, tw, th);
  if (!tgtTile.ok()) {
    return tgtTile.error();
  }
  const auto& tgtOpt = tgtTile.value();
  if (cp.erase && cp.mode == SmartFillMode::Below && !tgtOpt.has_value()) {
    return {};
  }
  std::vector<double> tileCov =
      computeActiveTileCoverage(box, tx, ty, x1, y1, env.width, env.height, scratch, env.counts);
  Result<const UnmixedTile*> utRes = ensureUnmixTile(tileCache, env, ty, tx);
  if (!utRes.ok()) {
    return utRes.error();
  }
  Result<const ImageRgba8*> inTile = env.reader->tileAt(tx, ty);
  if (!inTile.ok()) {
    return inTile.error();
  }
  Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tx, ty);
  if (!ovRes.ok()) {
    return ovRes.error();
  }
  if (overrideTileHasSubpixelEdge(ovRes.value())) {
    Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tx, ty);
    if (!boundRes.ok()) {
      return boundRes.error();
    }
    applyDamEdgeCoverageToTile(tileCov, box, ovRes.value(), boundRes.value(), inTile.value(),
                               utRes.value(), isPathADirectEnv(env), tx, ty, tw, th);
  }
  const ImageView tgtView = tgtOpt.has_value() ? viewOf(*tgtOpt) : ImageView{};
  const UnmixedTile& ut = *utRes.value();
  const ImageRgba8 comp =
      compositeLayer(viewOf(*inTile.value()), tgtView, ut.wF, ut.aInkF, tileCov, cp);
  const Result<void> wOk = sink.writeTile(tx, ty, comp, ut.wF, ut.aInkF, tileCov);
  if (!wOk.ok()) {
    return wOk.error();
  }
  if (env.counts != nullptr) {
    ++env.counts->tilesWritten;
  }
  if (checkCancelled(env.job)) {
    return cancelledError("after writing a tile");
  }
  return {};
}

bool boxTileMayHaveCoverage(const ActiveBoxData& box, std::int32_t tx, std::int32_t ty,
                            std::int32_t x1, std::int32_t y1) noexcept {
  const std::int32_t bw = box.ax1 - box.ax0;
  const std::int32_t pad = kMaxPinchSteps + 2;
  const std::int32_t sy0 = std::max(box.ay0, ty - pad);
  const std::int32_t sy1 = std::min(box.ay1, y1 + pad);
  const std::int32_t sx0 = std::max(box.ax0, tx - pad);
  const std::int32_t sx1 = std::min(box.ax1, x1 + pad);
  for (std::int32_t y = sy0; y < sy1; ++y) {
    const std::int8_t* row = box.labFlood.data() + idx2d(sx0 - box.ax0, y - box.ay0, bw);
    const std::int32_t len = sx1 - sx0;
    for (std::int32_t x = 0; x < len; ++x) {
      if (row[x] == 1) {
        return true;
      }
    }
  }
  if (!box.softCov.empty()) {
    const std::int32_t sx0 = box.ax0 + box.softCov.x0;
    const std::int32_t sy0 = box.ay0 + box.softCov.y0;
    const std::int32_t cy0 = std::max(sy0, ty);
    const std::int32_t cy1 = std::min(sy0 + box.softCov.h, y1);
    const std::int32_t cx0 = std::max(sx0, tx);
    const std::int32_t cx1 = std::min(sx0 + box.softCov.w, x1);
    for (std::int32_t y = cy0; y < cy1; ++y) {
      const float* scRow = box.softCov.cov.data() +
                           idx2d(cx0 - sx0, y - sy0, box.softCov.w);
      const std::int32_t len = cx1 - cx0;
      for (std::int32_t x = 0; x < len; ++x) {
        if (scRow[x] > 0.0f) {
          return true;
        }
      }
    }
  }
  return false;
}

Result<void> compositeActiveTileGrid(SmartTileSource& source, SmartTileSink& sink,
                                     TileLruCache<UnmixedTile>& tileCache, const UnmixEnv& env,
                                     const ActiveBoxData& box, RectI actBox, std::int32_t ts,
                                     const CompositeParams& cp) {
  // Keep exact sequential cancellation semantics whenever a JobContext is provided.
  if (env.job != nullptr) {
    Stage3Scratch scratch;
    for (std::int32_t ty = actBox.y0; ty < actBox.y1; ty += ts) {
      const std::int32_t y1 = std::min(ty + ts, env.height);
      for (std::int32_t tx = actBox.x0; tx < actBox.x1; tx += ts) {
        if (checkCancelled(env.job)) {
          sink.discard();
          return cancelledError("before compositing a tile");
        }
        const std::int32_t x1 = std::min(tx + ts, env.width);
        if (!boxTileMayHaveCoverage(box, tx, ty, x1, y1)) {
          continue;
        }
        const Result<void> ok = compositeAndWriteActiveTile(
            source, sink, tileCache, env, box, tx, ty, x1, y1, cp, scratch);
        if (!ok.ok()) {
          sink.discard();
          return ok.error();
        }
      }
    }
    if (checkCancelled(env.job)) {
      sink.discard();
      return cancelledError("after compositing active tiles");
    }
    return {};
  }

  // Parallel Stage 3 + parallel cache-miss unmix + composite path (100% thread-safe: all
  // SmartTileSource & SmartTileSink calls run strictly on the calling thread in row-major order!).
  const bool wantComp = sink.wantsComposite();
  const bool maskOnlyBelow = (!wantComp && cp.mode == SmartFillMode::Below && !cp.erase);
  static const std::vector<double> kAllOneTile(65536, 1.0);
  static const std::vector<double> kAllZeroTile(65536, 0.0);

  auto boxCoreAllZeroH8 = [&](std::int32_t tx, std::int32_t ty, std::int32_t x1,
                              std::int32_t y1) noexcept -> bool {
    if (tx < box.ax0 || x1 > box.ax1 || ty < box.ay0 || y1 > box.ay1) {
      return false;
    }
    const std::int32_t bw = box.ax1 - box.ax0;
    const std::int32_t w = x1 - tx;
    for (std::int32_t y = ty; y < y1; ++y) {
      const std::uint8_t* row = box.h8.data() + idx2d(tx - box.ax0, y - box.ay0, bw);
      std::int32_t x = 0;
#if defined(__AVX2__)
      for (; x + 32 <= w; x += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
        if (!_mm256_testz_si256(v, v)) {
          return false;
        }
      }
#endif
      for (; x < w; ++x) {
        if (row[x] != 0) {
          return false;
        }
      }
    }
    return true;
  };

  struct TileWork {
    std::int32_t tx = 0;
    std::int32_t ty = 0;
    std::int32_t x1 = 0;
    std::int32_t y1 = 0;
    bool allOne = false;
    bool useSharedAllOne = false;
    bool useSharedUniformWf = false;
    bool needParallelUnmix = false;
    bool hasDamEdge = false;
    std::optional<ImageRgba8> tgtOpt;
    const UnmixedTile* ut = nullptr;
    UnmixedTile localUt;
    HaloWindow pendingHw;
    const std::vector<std::uint8_t>* pendingBound = nullptr;
    const std::vector<std::uint8_t>* pendingOv = nullptr;
    const std::vector<std::uint8_t>* damEdgeOv = nullptr;
    const std::vector<std::uint8_t>* damEdgeBound = nullptr;
    const ImageRgba8* inTile = nullptr;
    std::vector<double> tileCov;
    ImageRgba8 comp;
  };
  const std::size_t safeCacheCap =
      (std::min(kMaxCachedInputTiles, kMaxCachedUnmixTiles) > 4
           ? (std::min(kMaxCachedInputTiles, kMaxCachedUnmixTiles) - 4)
           : std::size_t{1});
  const std::size_t batchCap = maskOnlyBelow ? std::size_t{256} : safeCacheCap;
  std::vector<TileWork> work;
  work.reserve(batchCap);
  std::size_t parallelWorkCount = 0;
  std::size_t stage3Count = 0;
  std::size_t damEdgeCount = 0;

  const std::size_t hwThreads = std::max<std::size_t>(1, std::thread::hardware_concurrency());
  const std::size_t maxWorkers = std::min<std::size_t>(hwThreads, 12);
  ScopedStage3ScratchPool scratchPool(maxWorkers);

  auto flushBatch = [&]() -> Result<void> {
    if (work.empty()) {
      return {};
    }
    const bool pathADirect = isPathADirectEnv(env);
    for (TileWork& tw : work) {
      if (wantComp || (tw.hasDamEdge && pathADirect)) {
        Result<const ImageRgba8*> inTile = env.reader->tileAt(tw.tx, tw.ty);
        if (!inTile.ok()) {
          sink.discard();
          return inTile.error();
        }
        tw.inTile = inTile.value();
      }
      if (tw.hasDamEdge) {
        Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tw.tx, tw.ty);
        if (!ovRes.ok()) {
          sink.discard();
          return ovRes.error();
        }
        Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tw.tx, tw.ty);
        if (!boundRes.ok()) {
          sink.discard();
          return boundRes.error();
        }
        tw.damEdgeOv = ovRes.value();
        tw.damEdgeBound = boundRes.value();
      }
    }
    if (env.counts != nullptr) {
      env.counts->stage3Tiles += stage3Count;
    }
    auto processOne = [&](std::size_t wi, std::size_t slot) {
      TileWork& tw = work[wi];
      Stage3Scratch& scratch = scratchPool.scratches[slot];
      const std::int32_t wTile = tw.x1 - tw.tx;
      const std::int32_t hTile = tw.y1 - tw.ty;
      const std::size_t tn = static_cast<std::size_t>(wTile) * static_cast<std::size_t>(hTile);
      if (tw.needParallelUnmix) {
        const std::int32_t px0 = tw.pendingHw.px0;
        const std::int32_t py0 = tw.pendingHw.py0;
        const std::int32_t pw = tw.pendingHw.px1 - px0;
        const std::int32_t ph = tw.pendingHw.py1 - py0;
        std::vector<std::uint8_t> core(
            static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
        for (std::int32_t y = tw.ty; y < tw.y1; ++y) {
          std::memset(core.data() + idx2d(tw.tx - px0, y - py0, pw), 1,
                      static_cast<std::size_t>(wTile));
        }
        const UnmixResult um = unmixTile(viewOf(tw.pendingHw.image), env.seedPx, env.options->mode,
                                         env.validatedInks, core, true, {}, env.options->tolerance);
        tw.localUt = cropUnmixedTile(um, tw.tx, tw.ty, px0, py0, pw, wTile, hTile,
                                     env.foundStrength);
        if (tw.pendingBound != nullptr) {
          applyBoundToTile(tw.localUt, *tw.pendingBound);
        }
        if (tw.pendingOv != nullptr) {
          applyOverrideToTile(tw.localUt, *tw.pendingOv, tw.pendingBound);
        }
        tw.pendingHw = HaloWindow{};
      }
      if (tw.allOne) {
        if (tn <= kAllOneTile.size()) {
          tw.useSharedAllOne = true;
        } else {
          tw.tileCov.assign(tn, 1.0);
        }
      } else {
        tw.tileCov = computeActiveTileCoverage(box, tw.tx, tw.ty, tw.x1, tw.y1, env.width,
                                               env.height, scratch, nullptr);
        if (tw.hasDamEdge) {
          const UnmixedTile* effUt = tw.needParallelUnmix ? &tw.localUt : tw.ut;
          applyDamEdgeCoverageToTile(tw.tileCov, box, tw.damEdgeOv, tw.damEdgeBound, tw.inTile,
                                     effUt, pathADirect, tw.tx, tw.ty, wTile, hTile);
        }
      }
      if (wantComp) {
        const ImageView tgtView = tw.tgtOpt.has_value() ? viewOf(*tw.tgtOpt) : ImageView{};
        const std::span<const double> covSpan =
            tw.useSharedAllOne ? std::span<const double>(kAllOneTile.data(), tn)
                               : std::span<const double>(tw.tileCov);
        const std::span<const double> wfSpan =
            tw.useSharedUniformWf
                ? std::span<const double>(kAllOneTile.data(), tn)
                : (tw.needParallelUnmix ? std::span<const double>(tw.localUt.wF)
                                        : std::span<const double>(tw.ut->wF));
        const std::span<const double> aiSpan =
            tw.useSharedUniformWf
                ? std::span<const double>(kAllZeroTile.data(), tn)
                : (tw.needParallelUnmix ? std::span<const double>(tw.localUt.aInkF)
                                        : std::span<const double>(tw.ut->aInkF));
        tw.comp = compositeLayer(viewOf(*tw.inTile), tgtView, wfSpan, aiSpan, covSpan, cp);
      } else {
        tw.comp.width = wTile;
        tw.comp.height = hTile;
      }
    };

    const std::size_t nThreads = (parallelWorkCount >= 2 && maxWorkers > 1)
                                     ? std::min<std::size_t>(parallelWorkCount, maxWorkers)
                                     : std::size_t{1};
    runParallelWork(work.size(), nThreads, processOne);

    static const std::span<const double> kEmptySpan{};
    for (TileWork& tw : work) {
      const std::size_t tn =
          static_cast<std::size_t>(tw.x1 - tw.tx) * static_cast<std::size_t>(tw.y1 - tw.ty);
      if (tw.needParallelUnmix) {
        if (env.counts != nullptr) {
          ++env.counts->unmixTiles;
        }
        const TileCoordKey key{tw.ty, tw.tx};
        tw.ut = tileCache.put(key, std::move(tw.localUt));
        if (env.counts != nullptr) {
          env.counts->peakCachedUnmixTiles =
              std::max(env.counts->peakCachedUnmixTiles, tileCache.peak());
        }
      }
      const std::span<const double> covSpan =
          tw.useSharedAllOne ? std::span<const double>(kAllOneTile.data(), tn)
                             : std::span<const double>(tw.tileCov);
      const std::span<const double> wfSpan =
          tw.useSharedUniformWf
              ? std::span<const double>(kAllOneTile.data(), tn)
              : (tw.ut != nullptr ? std::span<const double>(tw.ut->wF) : kEmptySpan);
      const std::span<const double> aiSpan =
          tw.useSharedUniformWf
              ? std::span<const double>(kAllZeroTile.data(), tn)
              : (tw.ut != nullptr ? std::span<const double>(tw.ut->aInkF) : kEmptySpan);
      const Result<void> wOk = sink.writeTile(tw.tx, tw.ty, tw.comp, wfSpan, aiSpan, covSpan);
      if (!wOk.ok()) {
        sink.discard();
        return wOk.error();
      }
      if (env.counts != nullptr) {
        ++env.counts->tilesWritten;
      }
    }
    work.clear();
    stage3Count = 0;
    parallelWorkCount = 0;
    damEdgeCount = 0;
    return {};
  };

  for (std::int32_t ty = actBox.y0; ty < actBox.y1; ty += ts) {
    const std::int32_t y1 = std::min(ty + ts, env.height);
    for (std::int32_t tx = actBox.x0; tx < actBox.x1; tx += ts) {
      const std::int32_t x1 = std::min(tx + ts, env.width);
      if (!boxTileMayHaveCoverage(box, tx, ty, x1, y1)) {
        continue;
      }
      if (work.size() >= batchCap || damEdgeCount >= safeCacheCap) {
        const Result<void> fl = flushBatch();
        if (!fl.ok()) {
          return fl.error();
        }
      }
      const std::int32_t tw = x1 - tx;
      const std::int32_t th = y1 - ty;
      const std::size_t tn = static_cast<std::size_t>(tw) * static_cast<std::size_t>(th);
      TileWork twItem;
      twItem.tx = tx;
      twItem.ty = ty;
      twItem.x1 = x1;
      twItem.y1 = y1;
      twItem.allOne = boxCoreAllLabel(box, tx, ty, x1, y1, 1);
      if (!twItem.allOne) {
        Result<const std::vector<std::uint8_t>*> ovCheck = env.reader->overrideAt(tx, ty);
        if (!ovCheck.ok()) {
          sink.discard();
          return ovCheck.error();
        }
        if (overrideTileHasSubpixelEdge(ovCheck.value())) {
          twItem.hasDamEdge = true;
          ++damEdgeCount;
        }
      }
      if (!maskOnlyBelow) {
        Result<std::optional<ImageRgba8>> tgtTile = source.readTargetTile(tx, ty, tw, th);
        if (!tgtTile.ok()) {
          sink.discard();
          return tgtTile.error();
        }
        if (cp.erase && cp.mode == SmartFillMode::Below && !tgtTile.value().has_value()) {
          continue;
        }
        if (wantComp) {
          twItem.tgtOpt = std::move(tgtTile).value();
        }
        // Fast path: pure interior tile with h8 == 0 everywhere has wF=1, aInkF=0!
        if (twItem.allOne && tn <= kAllOneTile.size() && boxCoreAllZeroH8(tx, ty, x1, y1)) {
          twItem.useSharedUniformWf = true;
        } else {
          const TileCoordKey key{ty, tx};
          if (const UnmixedTile* hit = tileCache.find(key); hit != nullptr) {
            twItem.ut = hit;
          } else if (isPathADirectEnv(env)) {
            Result<const UnmixedTile*> utRes = ensureUnmixTile(tileCache, env, ty, tx);
            if (!utRes.ok()) {
              sink.discard();
              return utRes.error();
            }
            twItem.ut = utRes.value();
          } else {
            Result<const ImageRgba8*> centerRes = env.reader->tileAt(tx, ty);
            if (!centerRes.ok()) {
              sink.discard();
              return centerRes.error();
            }
            Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tx, ty);
            if (!boundRes.ok()) {
              sink.discard();
              return boundRes.error();
            }
            Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tx, ty);
            if (!ovRes.ok()) {
              sink.discard();
              return ovRes.error();
            }
            if (tileAllMatchesSeed(*centerRes.value(), env.seedPx, env.options->mode) &&
                boundRes.value() == nullptr && ovRes.value() == nullptr &&
                tn <= kAllOneTile.size()) {
              twItem.useSharedUniformWf = true;
            } else {
              Result<HaloWindow> hw =
                  readHaloWindow(*env.reader, tx, ty, x1, y1, env.width, env.height, env.h1);
              if (!hw.ok()) {
                sink.discard();
                return hw.error();
              }
              twItem.needParallelUnmix = true;
              twItem.pendingHw = std::move(hw).value();
              twItem.pendingBound = boundRes.value();
              twItem.pendingOv = ovRes.value();
            }
          }
        }
      } else if (twItem.hasDamEdge && !isPathADirectEnv(env)) {
        const TileCoordKey key{ty, tx};
        if (const UnmixedTile* hit = tileCache.find(key); hit != nullptr) {
          twItem.ut = hit;
        } else {
          Result<const std::vector<std::uint8_t>*> boundRes = env.reader->boundAt(tx, ty);
          if (!boundRes.ok()) {
            sink.discard();
            return boundRes.error();
          }
          Result<const std::vector<std::uint8_t>*> ovRes = env.reader->overrideAt(tx, ty);
          if (!ovRes.ok()) {
            sink.discard();
            return ovRes.error();
          }
          Result<HaloWindow> hw =
              readHaloWindow(*env.reader, tx, ty, x1, y1, env.width, env.height, env.h1);
          if (!hw.ok()) {
            sink.discard();
            return hw.error();
          }
          twItem.needParallelUnmix = true;
          twItem.pendingHw = std::move(hw).value();
          twItem.pendingBound = boundRes.value();
          twItem.pendingOv = ovRes.value();
        }
      }
      if (!twItem.allOne) {
        ++stage3Count;
      }
      if (!twItem.allOne || twItem.needParallelUnmix) {
        ++parallelWorkCount;
      }
      work.push_back(std::move(twItem));
    }
  }
  return flushBatch();
}

Result<bool> runPathDStrengthAndReprobe(TileLruCache<UnmixedTile>& tileCache, UnmixEnv& env,
                                        std::int32_t sx, std::int32_t sy, std::int32_t ts,
                                        SmartFillTrace* trace, ActiveBoxData& box,
                                        std::vector<FoundStrength>& foundOut,
                                        std::optional<RectI>& actBox) {
  if (!actBox.has_value()) {
    return false;
  }
  Result<std::vector<FoundStrength>> foundRes = solveTiledStrength(env, box, *actBox);
  if (!foundRes.ok()) {
    return foundRes.error();
  }
  foundOut = std::move(foundRes).value();
  if (foundOut.empty()) {
    return true;
  }
  tileCache.clear();
  env.foundStrength = foundOut;
  const Result<void> reOk = expandActiveBoxAndFlood(tileCache, env, nullptr, sx, sy, trace, box);
  if (!reOk.ok()) {
    return reOk.error();
  }
  actBox = computeActiveTileBounds(box, ts, env.width, env.height);
  return actBox.has_value();
}

Result<std::optional<Rgba8>> readSeedPixelChecked(CachedTileReader& reader, std::int32_t w,
                                                  std::int32_t h, std::int32_t sx, std::int32_t sy,
                                                  const SmartFillOptions& options) {
  std::optional<Error> boundErr;
  if (reader.isBoundedOut(sx, sy, boundErr)) {
    if (boundErr.has_value()) {
      return *boundErr;
    }
    return std::optional<Rgba8>{std::nullopt};
  }
  const std::int32_t swX0 = std::max(0, sx - 16);
  const std::int32_t swY0 = std::max(0, sy - 16);
  Result<ImageRgba8> seedWin =
      reader.readWindow(swX0, swY0, std::min(w, sx + 17), std::min(h, sy + 17));
  if (!seedWin.ok()) {
    return seedWin.error();
  }
  return std::optional<Rgba8>{resolveSeedPx(viewOf(seedWin.value()), sx - swX0, sy - swY0,
                                            options.mode, options.knownInks)};
}

}  // namespace

Result<void> runSmartFillTiled(SmartTileSource& source, SmartTileSink& sink, std::int32_t sx,
                               std::int32_t sy, const SmartFillOptions& options, JobContext* job,
                               SmartFillTrace* trace, SmartFillCounts* counts) {
  const std::int32_t w = source.width();
  const std::int32_t h = source.height();
  if (w <= 0 || h <= 0 || sx < 0 || sx >= w || sy < 0 || sy >= h) {
    return {};
  }
  const std::int32_t ts = std::max(options.tileSize, 1);
  CachedTileReader reader(source, ts, counts, job);
  Result<std::optional<Rgba8>> seedRes = readSeedPixelChecked(reader, w, h, sx, sy, options);
  if (!seedRes.ok()) {
    return seedRes.error();
  }
  const std::optional<Rgba8> seedOpt = seedRes.value();
  if (!seedOpt.has_value()) {
    return {};
  }
  const Rgba8 seedPx = *seedOpt;
  const std::int32_t h1 = stage1HaloFor(options.mode, seedPx.a);

  Result<std::vector<Rgb8>> valRes =
      validateInksTiled(reader, w, h, sx, sy, seedPx, h1, options, counts);
  if (!valRes.ok()) {
    return valRes.error();
  }
  const std::vector<Rgb8> validatedInks = std::move(valRes).value();
  const bool needStrength = (options.mode == SmartFillMode::SameOpaque) && validatedInks.empty();

  TileLruCache<UnmixedTile> tileCache(kMaxCachedUnmixTiles);
  UnmixEnv env{.reader = &reader,
               .width = w,
               .height = h,
               .h1 = h1,
               .seedPx = seedPx,
               .validatedInks = validatedInks,
               .options = &options,
               .foundStrength = {},
               .job = job,
               .counts = counts};
  Result<ActiveBoxData> boxRes = discoverActiveBoxAndFlood(tileCache, env, sx, sy, trace);
  if (!boxRes.ok()) {
    return boxRes.error();
  }
  ActiveBoxData box = std::move(boxRes).value();
  std::optional<RectI> actBox = computeActiveTileBounds(box, ts, w, h);
  if (!actBox.has_value()) {
    return {};
  }
  std::vector<FoundStrength> foundStrength;
  if (needStrength) {
    Result<bool> keepGoing =
        runPathDStrengthAndReprobe(tileCache, env, sx, sy, ts, trace, box, foundStrength, actBox);
    if (!keepGoing.ok()) {
      return keepGoing.error();
    }
    if (!keepGoing.value()) {
      return {};
    }
  }
  Result<Rgba8> targetSeedRes = readTargetSeedPixel(source, sx, sy, ts, w, h, options.mode, job);
  if (!targetSeedRes.ok()) {
    return targetSeedRes.error();
  }
  const CompositeParams cp{.mode = options.mode,
                           .seedPx = seedPx,
                           .fillColor = options.fillColor,
                           .erase = options.erase,
                           .opacity = options.opacity,
                           .targetSeedPx = targetSeedRes.value()};
  Result<void> compRes = compositeActiveTileGrid(source, sink, tileCache, env, box, *actBox, ts, cp);
  if (compRes.ok() && trace != nullptr) {
    trace->h8 = std::move(box.h8);
    if (trace->hasDeferred) {
      trace->deferredLab0 = std::move(box.lab0);
      trace->deferredBgO = std::move(box.bgO);
    }
  }
  return compRes;
}

void finishDeferredTrace(SmartFillTrace& trace) {
  if (!trace.hasDeferred) {
    return;
  }
  trace.hasDeferred = false;
  const std::int32_t bw = trace.width;
  const std::int32_t bh = trace.height;
  if (bw <= 0 || bh <= 0 ||
      trace.h8.size() != static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh) ||
      trace.deferredLab0.size() != trace.h8.size()) {
    std::vector<std::int8_t>().swap(trace.deferredLab0);
    std::vector<std::uint8_t>().swap(trace.deferredBgO);
    return;
  }
  const std::int32_t lsx = trace.deferredSeedX;
  const std::int32_t lsy = trace.deferredSeedY;
  if (lsx >= 0 && lsx < bw && lsy >= 0 && lsy < bh &&
      trace.deferredLab0[idx2d(lsx, lsy, bw)] == 1) {
    recordInteriorTrace(trace, trace.deferredLab0, trace.h8, bw, bh, lsx, lsy);
    (void)orderedFlood(trace.h8, trace.deferredLab0, bw, bh, &trace, nullptr);
  } else {
    std::vector<std::int8_t> lab0 = computeRegions(trace.h8, bw, bh, lsx, lsy, trace.deferredBgO,
                                                   trace.deferredGap, &trace, nullptr);
    (void)orderedFlood(trace.h8, lab0, bw, bh, &trace, nullptr);
  }
  std::vector<std::int8_t>().swap(trace.deferredLab0);
  std::vector<std::uint8_t>().swap(trace.deferredBgO);
}

void clearSmartFillScratchPool() noexcept {
  {
    std::lock_guard<std::mutex> lk(stage3PoolMutex());
    std::vector<Stage3Scratch>().swap(stage3PoolStorage());
  }
  clearGapRegionsScratchPool();
}

}  // namespace sf::fill::smart
