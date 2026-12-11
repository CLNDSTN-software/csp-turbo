#pragma once

// Internal bounded-LRU tile caches and cancellation helpers for the tiled Smart Fill v6 runner.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "sf/foundation/error.hpp"

#include "smart_fill.hpp"

namespace sf::fill::smart::detail {

using TileCoordKey = std::pair<std::int32_t, std::int32_t>;

[[nodiscard]] inline std::size_t tiledIdx2d(std::int32_t x, std::int32_t y,
                                            std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

[[nodiscard]] inline std::int32_t stage1HaloFor(SmartFillMode mode, std::uint8_t sa) noexcept {
  if (mode == SmartFillMode::Below && sa < 255) {
    return 0;
  }
  if (sa == 0) {
    return mode == SmartFillMode::SameTransparent ? (kInkWindow + 1) : 0;
  }
  if (mode == SmartFillMode::SameTransparent) {
    return 5;
  }
  return kStage1OpaqueHalo;
}

[[nodiscard]] inline bool checkCancelled(const JobContext* job) noexcept {
  return job != nullptr && job->cancelled();
}

[[nodiscard]] inline Error cancelledError(const char* where) {
  return Error{.code = ErrorCode::Cancelled,
               .userMessage = "The fill was cancelled. Nothing changed.",
               .logDetail = std::string("fill: cancelled ") + where};
}

// Bounded O(log K) LRU cache keyed by tile origin `(ty, tx)`.
template <typename T>
class TileLruCache {
 public:
  explicit TileLruCache(std::size_t capacity) : capacity_(std::max<std::size_t>(capacity, 1)) {}

  [[nodiscard]] T* find(TileCoordKey key) noexcept {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return nullptr;
    }
    lru_.splice(lru_.begin(), lru_, it->second);
    return &it->second->second;
  }

  [[nodiscard]] T* put(TileCoordKey key, T value) {
    if (auto it = index_.find(key); it != index_.end()) {
      it->second->second = std::move(value);
      lru_.splice(lru_.begin(), lru_, it->second);
      return &it->second->second;
    }
    if (index_.size() >= capacity_) {
      index_.erase(lru_.back().first);
      lru_.pop_back();
    }
    lru_.emplace_front(key, std::move(value));
    index_.emplace(key, lru_.begin());
    peak_ = std::max(peak_, static_cast<std::uint64_t>(index_.size()));
    return &lru_.front().second;
  }

  void clear() noexcept {
    index_.clear();
    lru_.clear();
  }

  [[nodiscard]] std::uint64_t peak() const noexcept { return peak_; }

 private:
  using ListType = std::list<std::pair<TileCoordKey, T>>;
  std::size_t capacity_;
  ListType lru_;
  std::map<TileCoordKey, typename ListType::iterator> index_;
  std::uint64_t peak_ = 0;
};

// Bounded-LRU tile reader over a SmartTileSource with mid-run cancellation checks.
class CachedTileReader {
 public:
  CachedTileReader(SmartTileSource& source, std::int32_t tileSize, SmartFillCounts* counts,
                   JobContext* job)
      : source_(source),
        width_(source.width()),
        height_(source.height()),
        tileSize_(std::max(tileSize, 1)),
        counts_(counts),
        job_(job),
        cache_(kMaxCachedInputTiles),
        boundCache_(kMaxCachedInputTiles),
        overrideCache_(kMaxCachedInputTiles) {}

  [[nodiscard]] Result<const std::vector<std::uint8_t>*> overrideAt(std::int32_t tx, std::int32_t ty) {
    if (checkCancelled(job_)) {
      return cancelledError("before reading an override tile");
    }
    const TileCoordKey key{ty, tx};
    if (const auto* hit = overrideCache_.find(key); hit != nullptr) {
      return hit->has_value() ? &(*hit).value() : nullptr;
    }
    const std::int32_t tw = std::min(tx + tileSize_, width_) - tx;
    const std::int32_t th = std::min(ty + tileSize_, height_) - ty;
    Result<std::optional<std::vector<std::uint8_t>>> ov = source_.readOverrideTile(tx, ty, tw, th);
    if (!ov.ok()) {
      return ov.error();
    }
    const auto* stored = overrideCache_.put(key, std::move(ov).value());
    return stored->has_value() ? &(*stored).value() : nullptr;
  }

  [[nodiscard]] Result<const std::vector<std::uint8_t>*> boundAt(std::int32_t tx, std::int32_t ty) {
    if (checkCancelled(job_)) {
      return cancelledError("before reading a selection tile");
    }
    const TileCoordKey key{ty, tx};
    if (const auto* hit = boundCache_.find(key); hit != nullptr) {
      return hit->has_value() ? &(*hit).value() : nullptr;
    }
    const std::int32_t tw = std::min(tx + tileSize_, width_) - tx;
    const std::int32_t th = std::min(ty + tileSize_, height_) - ty;
    Result<std::optional<std::vector<std::uint8_t>>> bound = source_.readBoundTile(tx, ty, tw, th);
    if (!bound.ok()) {
      return bound.error();
    }
    if (checkCancelled(job_)) {
      return cancelledError("after reading a selection tile");
    }
    const auto* stored = boundCache_.put(key, std::move(bound).value());
    return stored->has_value() ? &(*stored).value() : nullptr;
  }

  [[nodiscard]] bool isBoundedOut(std::int32_t x, std::int32_t y, std::optional<Error>& err) {
    if (err.has_value()) {
      return true;
    }
    const std::int32_t tx = (x / tileSize_) * tileSize_;
    const std::int32_t ty = (y / tileSize_) * tileSize_;
    const std::vector<std::uint8_t>* bptr = nullptr;
    if (lastBoundValid_ && tx == lastBoundTx_ && ty == lastBoundTy_) {
      bptr = lastBoundPtr_;
    } else {
      Result<const std::vector<std::uint8_t>*> got = boundAt(tx, ty);
      if (!got.ok()) {
        err = got.error();
        return true;
      }
      bptr = got.value();
      lastBoundTx_ = tx;
      lastBoundTy_ = ty;
      lastBoundPtr_ = bptr;
      lastBoundValid_ = true;
    }
    if (bptr == nullptr) {
      return false;
    }
    const std::int32_t tw = std::min(tx + tileSize_, width_) - tx;
    return (*bptr)[tiledIdx2d(x - tx, y - ty, tw)] == 0;
  }

  [[nodiscard]] Result<const ImageRgba8*> tileAt(std::int32_t tx, std::int32_t ty) {
    if (checkCancelled(job_)) {
      return cancelledError("before reading a tile");
    }
    if (lastTile_ != nullptr && tx == lastTileTx_ && ty == lastTileTy_) {
      return lastTile_;
    }
    const TileCoordKey key{ty, tx};
    if (const ImageRgba8* hit = cache_.find(key); hit != nullptr) {
      lastTileTx_ = tx;
      lastTileTy_ = ty;
      lastTile_ = hit;
      return hit;
    }
    const std::int32_t tw = std::min(tx + tileSize_, width_) - tx;
    const std::int32_t th = std::min(ty + tileSize_, height_) - ty;
    Result<ImageRgba8> tile = source_.readInputTile(tx, ty, tw, th);
    if (!tile.ok()) {
      return tile.error();
    }
    if (checkCancelled(job_)) {
      return cancelledError("after reading a tile");
    }
    if (counts_ != nullptr) {
      ++counts_->tilesRead;
    }
    const ImageRgba8* stored = cache_.put(key, std::move(tile).value());
    if (counts_ != nullptr) {
      counts_->peakCachedInputTiles = std::max(counts_->peakCachedInputTiles, cache_.peak());
    }
    lastTileTx_ = tx;
    lastTileTy_ = ty;
    lastTile_ = stored;
    return stored;
  }

  [[nodiscard]] Result<ImageRgba8> readWindow(std::int32_t x0, std::int32_t y0, std::int32_t x1,
                                              std::int32_t y1) {
    ImageRgba8 out;
    out.width = x1 - x0;
    out.height = y1 - y0;
    out.pixels.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height));
    const std::int32_t tyStart = (y0 / tileSize_) * tileSize_;
    const std::int32_t txStart = (x0 / tileSize_) * tileSize_;
    for (std::int32_t ty = tyStart; ty < y1; ty += tileSize_) {
      for (std::int32_t tx = txStart; tx < x1; tx += tileSize_) {
        Result<const ImageRgba8*> got = tileAt(tx, ty);
        if (!got.ok()) {
          return got.error();
        }
        const ImageRgba8& tile = *got.value();
        const std::int32_t oy0 = std::max(ty, y0);
        const std::int32_t oy1 = std::min(ty + tile.height, y1);
        const std::int32_t ox0 = std::max(tx, x0);
        const std::int32_t ox1 = std::min(tx + tile.width, x1);
        for (std::int32_t y = oy0; y < oy1; ++y) {
          for (std::int32_t x = ox0; x < ox1; ++x) {
            out.at(x - x0, y - y0) = tile.at(x - tx, y - ty);
          }
        }
      }
    }
    return out;
  }

  [[nodiscard]] Rgba8 readPixelBestEffort(std::int32_t x, std::int32_t y,
                                          std::optional<Error>& err) {
    if (err.has_value()) {
      return Rgba8{};
    }
    const std::int32_t tx = (x / tileSize_) * tileSize_;
    const std::int32_t ty = (y / tileSize_) * tileSize_;
    if (lastTile_ != nullptr && tx == lastTileTx_ && ty == lastTileTy_) {
      return lastTile_->at(x - tx, y - ty);
    }
    Result<const ImageRgba8*> got = tileAt(tx, ty);
    if (!got.ok()) {
      err = got.error();
      return Rgba8{};
    }
    return got.value()->at(x - tx, y - ty);
  }

  [[nodiscard]] std::int32_t tileSize() const noexcept { return tileSize_; }
  [[nodiscard]] JobContext* job() const noexcept { return job_; }

 private:
  SmartTileSource& source_;
  std::int32_t width_;
  std::int32_t height_;
  std::int32_t tileSize_;
  SmartFillCounts* counts_;
  JobContext* job_;
  TileLruCache<ImageRgba8> cache_;
  TileLruCache<std::optional<std::vector<std::uint8_t>>> boundCache_;
  TileLruCache<std::optional<std::vector<std::uint8_t>>> overrideCache_;
  std::int32_t lastTileTx_ = -1;
  std::int32_t lastTileTy_ = -1;
  const ImageRgba8* lastTile_ = nullptr;
  std::int32_t lastBoundTx_ = -1;
  std::int32_t lastBoundTy_ = -1;
  const std::vector<std::uint8_t>* lastBoundPtr_ = nullptr;
  bool lastBoundValid_ = false;
};

struct UnmixedTile {
  std::int32_t w = 0;
  std::int32_t h = 0;
  std::vector<double> wF;
  std::vector<double> aInkF;
  std::vector<std::uint8_t> h8;
  std::vector<std::uint8_t> bgO;
};

struct UnmixEnv {
  CachedTileReader* reader = nullptr;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::int32_t h1 = 0;
  Rgba8 seedPx{};
  std::span<const Rgb8> validatedInks{};
  const SmartFillOptions* options = nullptr;
  std::span<const FoundStrength> foundStrength{};
  JobContext* job = nullptr;
  SmartFillCounts* counts = nullptr;
};

struct ActiveBoxData {
  std::int32_t ay0 = 0;
  std::int32_t ay1 = 0;
  std::int32_t ax0 = 0;
  std::int32_t ax1 = 0;
  std::vector<std::uint8_t> h8;
  std::vector<std::uint8_t> bgO;
  std::vector<std::int8_t> lab0;
  std::vector<std::int8_t> labFlood;
  SoftBrushCovBox softCov;  // Tight-cropped soft-brush feathering box (empty on crisp lineart)
};

struct HaloWindow {
  std::int32_t px0 = 0;
  std::int32_t py0 = 0;
  std::int32_t px1 = 0;
  std::int32_t py1 = 0;
  ImageRgba8 image;
};

[[nodiscard]] inline Result<HaloWindow> readHaloWindow(CachedTileReader& reader, std::int32_t tx,
                                                       std::int32_t ty, std::int32_t x1,
                                                       std::int32_t y1, std::int32_t width,
                                                       std::int32_t height, std::int32_t h1) {
  HaloWindow hw;
  hw.py0 = std::max(0, ty - h1);
  hw.py1 = std::min(height, y1 + h1);
  hw.px0 = std::max(0, tx - h1);
  hw.px1 = std::min(width, x1 + h1);
  Result<ImageRgba8> win = reader.readWindow(hw.px0, hw.py0, hw.px1, hw.py1);
  if (!win.ok()) {
    return win.error();
  }
  hw.image = std::move(win.value());
  return hw;
}

}  // namespace sf::fill::smart::detail
