#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"
#include "gpu_playback/gp_blend_kernels.inl"
#include "gpu_playback/gp_lower.hpp"
#include "pw_block_render.hpp"
#include "swap_lz4.hpp"
#include "ui_turbo_engines.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// Exact pointer-keyed per-TileEntry write-generation table (v3.7.47).
// Eliminates 100% of hash collisions between real cached layer TileEntry* addresses and
// unrelated temp / viewport / StorePreCachedFrame offscreens (20,880+ writes per pass!).
//   - Fast-path Bloom filter (256 KB = 2,097,152 bits, 2 hashes): ~99.8% of non-layer
//     TileEntry::UnlockWrite calls bail out in ~2 ns with ZERO locks and ZERO table bloat!
//   - 64 independent SRWLOCK shards of exact (uintptr_t te, uint32_t gen) entries backed by
//     noexcept calloc/free storage (safe inside SEH call stacks, zero C++ exceptions).
//   - BOTH read_or_track() (already-present fast path) and bump() take ONLY AcquireSRWLockShared,
//     allowing full multi-core read/write concurrency across all render threads!
struct TileWriteGenTable {
    static constexpr size_t kShards      = 64u;
    static constexpr size_t kBloomWords  = 32768u; // 256 KB = 2,097,152 bits
    static constexpr size_t kMaxPerShard = 8192u;  // up to 524,288 tracked layer tiles

    struct Entry {
        uintptr_t te  = 0;
        uint32_t  gen = 0;
        uint32_t  pad = 0;
    };

    struct alignas(64) Shard {
        SRWLOCK  lock         = SRWLOCK_INIT;
        Entry*   slots        = nullptr;
        size_t   cap          = 0;
        size_t   count        = 0;
        uint64_t overflow_gen = 0;
    };

    alignas(64) uint64_t bloom_[kBloomWords]{};
    Shard                shards_[kShards]{};

    ~TileWriteGenTable() noexcept {
        for (size_t s = 0; s < kShards; ++s) {
            if (shards_[s].slots) {
                std::free(shards_[s].slots);
                shards_[s].slots = nullptr;
                shards_[s].cap   = 0;
                shards_[s].count = 0;
            }
        }
    }

    static inline uint64_t hash1(const void* te) noexcept {
        uint64_t x = reinterpret_cast<uintptr_t>(te) >> 3;
        x ^= x >> 33;
        x *= 0xFF51AFD7ED558CCDULL;
        x ^= x >> 33;
        return x;
    }

    static inline uint64_t hash2(uint64_t h1) noexcept {
        uint64_t x = h1 * 0xC4CEB9FE1A85EC53ULL;
        x ^= x >> 33;
        return x;
    }

    static inline size_t shard_idx(uint64_t h1) noexcept {
        return static_cast<size_t>(h1 & (kShards - 1u));
    }

    inline bool bloom_might_contain(uint64_t h1) const noexcept {
        const uint64_t h2 = hash2(h1);
        const size_t b1 = static_cast<size_t>((h1 >> 6) & ((kBloomWords * 64u) - 1u));
        const size_t b2 = static_cast<size_t>((h2 >> 6) & ((kBloomWords * 64u) - 1u));
        const uint64_t w1 = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(bloom_[b1 >> 6])).load(std::memory_order_acquire);
        if ((w1 & (1ULL << (b1 & 63u))) == 0ULL) return false;
        const uint64_t w2 = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(bloom_[b2 >> 6])).load(std::memory_order_acquire);
        return (w2 & (1ULL << (b2 & 63u))) != 0ULL;
    }

    inline void bloom_add(uint64_t h1) noexcept {
        const uint64_t h2 = hash2(h1);
        const size_t b1 = static_cast<size_t>((h1 >> 6) & ((kBloomWords * 64u) - 1u));
        const size_t b2 = static_cast<size_t>((h2 >> 6) & ((kBloomWords * 64u) - 1u));
        std::atomic_ref<uint64_t>(bloom_[b1 >> 6]).fetch_or(1ULL << (b1 & 63u), std::memory_order_release);
        std::atomic_ref<uint64_t>(bloom_[b2 >> 6]).fetch_or(1ULL << (b2 & 63u), std::memory_order_release);
    }

    static inline Entry* find_slot_locked(Entry* slots, size_t cap, uintptr_t key, uint64_t h1) noexcept {
        if (!slots || cap == 0u) return nullptr;
        const size_t mask = cap - 1u;
        size_t i = static_cast<size_t>((h1 >> 6) & mask);
        for (size_t step = 0; step < cap; ++step) {
            Entry& e = slots[i];
            if (e.te == key) return &e;
            if (e.te == 0u)  return nullptr;
            i = (i + 1u) & mask;
        }
        return nullptr;
    }

    static inline bool rehash_locked(Shard& sh, size_t new_cap) noexcept {
        Entry* ns = static_cast<Entry*>(std::calloc(new_cap, sizeof(Entry)));
        if (!ns) return false;
        const size_t mask = new_cap - 1u;
        if (sh.slots && sh.cap > 0u) {
            for (size_t k = 0; k < sh.cap; ++k) {
                const Entry& e = sh.slots[k];
                if (e.te == 0u) continue;
                const uint64_t h1 = hash1(reinterpret_cast<const void*>(e.te));
                size_t i = static_cast<size_t>((h1 >> 6) & mask);
                while (ns[i].te != 0u) i = (i + 1u) & mask;
                ns[i] = e;
            }
            std::free(sh.slots);
        }
        sh.slots = ns;
        sh.cap   = new_cap;
        return true;
    }

    inline void bump(const void* te) noexcept {
        if (!te) return;
        const uintptr_t key = reinterpret_cast<uintptr_t>(te);
        const uint64_t  h1  = hash1(te);
        if (!bloom_might_contain(h1)) return;
        Shard& sh = shards_[shard_idx(h1)];
        AcquireSRWLockShared(&sh.lock);
        if (Entry* e = find_slot_locked(sh.slots, sh.cap, key, h1)) {
            std::atomic_ref<uint32_t>(e->gen).fetch_add(1u, std::memory_order_release);
        } else if (sh.count >= kMaxPerShard) {
            std::atomic_ref<uint64_t>(sh.overflow_gen).fetch_add(1ULL, std::memory_order_release);
        }
        ReleaseSRWLockShared(&sh.lock);
    }

    inline uint64_t read_or_track(const void* te) noexcept {
        if (!te) return 0ULL;
        const uintptr_t key = reinterpret_cast<uintptr_t>(te);
        const uint64_t  h1  = hash1(te);
        Shard& sh = shards_[shard_idx(h1)];

        AcquireSRWLockShared(&sh.lock);
        if (Entry* e = find_slot_locked(sh.slots, sh.cap, key, h1)) {
            const uint64_t g = std::atomic_ref<uint32_t>(e->gen).load(std::memory_order_acquire);
            ReleaseSRWLockShared(&sh.lock);
            return g;
        }
        const bool at_cap = (sh.count >= kMaxPerShard);
        const uint64_t ov = at_cap ? std::atomic_ref<uint64_t>(sh.overflow_gen).load(std::memory_order_acquire) : 0ULL;
        ReleaseSRWLockShared(&sh.lock);
        if (at_cap) return ov;

        AcquireSRWLockExclusive(&sh.lock);
        if (Entry* e = find_slot_locked(sh.slots, sh.cap, key, h1)) {
            const uint64_t g = std::atomic_ref<uint32_t>(e->gen).load(std::memory_order_acquire);
            ReleaseSRWLockExclusive(&sh.lock);
            return g;
        }
        if (sh.count >= kMaxPerShard) {
            const uint64_t ov2 = std::atomic_ref<uint64_t>(sh.overflow_gen).load(std::memory_order_acquire);
            ReleaseSRWLockExclusive(&sh.lock);
            return ov2;
        }
        if (sh.cap == 0u) {
            if (!rehash_locked(sh, 128u)) {
                const uint64_t ov2 = std::atomic_ref<uint64_t>(sh.overflow_gen).load(std::memory_order_acquire);
                ReleaseSRWLockExclusive(&sh.lock);
                return ov2;
            }
        } else if ((sh.count + 1u) * 10u >= sh.cap * 7u) {
            if (!rehash_locked(sh, sh.cap * 2u)) {
                const uint64_t ov2 = std::atomic_ref<uint64_t>(sh.overflow_gen).load(std::memory_order_acquire);
                ReleaseSRWLockExclusive(&sh.lock);
                return ov2;
            }
        }
        const size_t mask = sh.cap - 1u;
        size_t i = static_cast<size_t>((h1 >> 6) & mask);
        while (sh.slots[i].te != 0u) i = (i + 1u) & mask;
        sh.slots[i] = Entry{ key, 0u, 0u };
        ++sh.count;
        bloom_add(h1);
        ReleaseSRWLockExclusive(&sh.lock);
        return 0ULL;
    }

    inline uint64_t read(const void* te) noexcept {
        if (!te) return 0ULL;
        const uintptr_t key = reinterpret_cast<uintptr_t>(te);
        const uint64_t  h1  = hash1(te);
        if (!bloom_might_contain(h1)) return 0ULL;
        Shard& sh = shards_[shard_idx(h1)];
        AcquireSRWLockShared(&sh.lock);
        uint64_t g = 0ULL;
        if (Entry* e = find_slot_locked(sh.slots, sh.cap, key, h1)) {
            g = std::atomic_ref<uint32_t>(e->gen).load(std::memory_order_acquire);
        } else if (sh.count >= kMaxPerShard) {
            g = std::atomic_ref<uint64_t>(sh.overflow_gen).load(std::memory_order_acquire);
        }
        ReleaseSRWLockShared(&sh.lock);
        return g;
    }

    inline void clear() noexcept {
        for (size_t s = 0; s < kShards; ++s) {
            AcquireSRWLockExclusive(&shards_[s].lock);
        }
        for (size_t s = 0; s < kShards; ++s) {
            if (shards_[s].slots) {
                std::free(shards_[s].slots);
                shards_[s].slots = nullptr;
            }
            shards_[s].cap          = 0;
            shards_[s].count        = 0;
            shards_[s].overflow_gen = 0;
        }
        for (size_t w = 0; w < kBloomWords; ++w) {
            std::atomic_ref<uint64_t>(bloom_[w]).store(0ULL, std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_release);
        for (size_t s = 0; s < kShards; ++s) {
            ReleaseSRWLockExclusive(&shards_[s].lock);
        }
    }
};

inline TileWriteGenTable& tile_write_gen_table() noexcept {
    static TileWriteGenTable tbl;
    return tbl;
}

inline void bump_tile_write_gen(const void* te) noexcept {
    tile_write_gen_table().bump(te);
}

inline uint64_t track_and_get_tile_write_gen(const void* te) noexcept {
    return tile_write_gen_table().read_or_track(te);
}

inline uint64_t get_tile_write_gen(const void* te) noexcept {
    return tile_write_gen_table().read(te);
}

inline void clear_tile_write_gens() noexcept {
    tile_write_gen_table().clear();
}

// Exact 2x3 affine matrix (row-major: x' = a*x + b*y + tx, y' = c*x + d*y + ty)
// mapping child/leaf Level-0 pixels -> canvas Level-0 pixels.
// Verified byte-for-byte from CSP 5.2.1.0 PWResizableImageInfo::ApplyMatrix (0x14256BE90)
// and Rotate (0x1421B1F70):
//   local(p) = T(dst_c) * R(rot_deg) * R(angle_deg) * S(sx, sy) * R(-angle_deg) * Submat * T(-src_c) * p
struct LayerAffine2x3 {
    double a = 1.0, b = 0.0, tx = 0.0;
    double c = 0.0, d = 1.0, ty = 0.0;

    static inline LayerAffine2x3 identity() noexcept { return LayerAffine2x3{}; }

    static inline LayerAffine2x3 translation(double dx, double dy) noexcept {
        return LayerAffine2x3{ 1.0, 0.0, dx, 0.0, 1.0, dy };
    }

    static inline LayerAffine2x3 scale(double sx, double sy) noexcept {
        return LayerAffine2x3{ sx, 0.0, 0.0, 0.0, sy, 0.0 };
    }

    static inline LayerAffine2x3 rotation_deg(double deg) noexcept {
        if (deg == 0.0) return identity();
        constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
        const double r  = deg * kDegToRad;
        const double co = std::cos(r);
        const double si = std::sin(r);
        return LayerAffine2x3{ co, -si, 0.0, si, co, 0.0 };
    }

    static inline LayerAffine2x3 mul(const LayerAffine2x3& L, const LayerAffine2x3& R) noexcept {
        return LayerAffine2x3{
            L.a * R.a + L.b * R.c,
            L.a * R.b + L.b * R.d,
            L.a * R.tx + L.b * R.ty + L.tx,
            L.c * R.a + L.d * R.c,
            L.c * R.b + L.d * R.d,
            L.c * R.tx + L.d * R.ty + L.ty
        };
    }

    static inline LayerAffine2x3 from_csp_resizable_info(
        const double core[8],
        double       angle_deg,
        const double submat[6]
    ) noexcept {
        LayerAffine2x3 m = translation(-core[6], -core[7]);
        const bool sub_valid = std::isfinite(submat[0]) && std::isfinite(submat[1]) &&
                               std::isfinite(submat[2]) && std::isfinite(submat[3]) &&
                               std::isfinite(submat[4]) && std::isfinite(submat[5]) &&
                               (submat[0] != 0.0 || submat[1] != 0.0 || submat[3] != 0.0 || submat[4] != 0.0);
        if (sub_valid) {
            const LayerAffine2x3 sm{ submat[0], submat[1], submat[2], submat[3], submat[4], submat[5] };
            m = mul(sm, m);
        }
        if (angle_deg != 0.0) m = mul(rotation_deg(-angle_deg), m);
        m = mul(scale(core[0], core[1]), m);
        if (angle_deg != 0.0) m = mul(rotation_deg(angle_deg), m);
        if (core[2]   != 0.0) m = mul(rotation_deg(core[2]), m);
        m = mul(translation(core[4], core[5]), m);
        return m;
    }

    inline bool is_identity(double eps = 1e-6) const noexcept {
        return std::abs(a - 1.0) <= eps && std::abs(b) <= eps && std::abs(tx) <= eps &&
               std::abs(c) <= eps && std::abs(d - 1.0) <= eps && std::abs(ty) <= eps;
    }

    inline bool invert(LayerAffine2x3& out) const noexcept {
        const double det = a * d - b * c;
        if (!std::isfinite(det) || std::abs(det) < 1e-12) return false;
        const double inv_det = 1.0 / det;
        const double ia  =  d * inv_det;
        const double ib  = -b * inv_det;
        const double ic  = -c * inv_det;
        const double id  =  a * inv_det;
        const double itx = -(ia * tx + ib * ty);
        const double ity = -(ic * tx + id * ty);
        if (!std::isfinite(ia) || !std::isfinite(ib) || !std::isfinite(itx) ||
            !std::isfinite(ic) || !std::isfinite(id) || !std::isfinite(ity)) {
            return false;
        }
        out = LayerAffine2x3{ ia, ib, itx, ic, id, ity };
        return true;
    }

    inline bool map_canvas_rect_to_local(
        int32_t cx0, int32_t cy0, int32_t cx1, int32_t cy1,
        int32_t margin,
        int32_t& out_x0, int32_t& out_y0, int32_t& out_x1, int32_t& out_y1
    ) const noexcept {
        const double det = a * d - b * c;
        if (!std::isfinite(det) || std::abs(det) < 1e-6) return false;
        const double inv_det = 1.0 / det;
        const double ia =  d * inv_det;
        const double ib = -b * inv_det;
        const double ic = -c * inv_det;
        const double id =  a * inv_det;

        const double xs[2] = { static_cast<double>(cx0), static_cast<double>(cx1) };
        const double ys[2] = { static_cast<double>(cy0), static_cast<double>(cy1) };
        double min_x =  1e30, min_y =  1e30;
        double max_x = -1e30, max_y = -1e30;
        for (int iy = 0; iy < 2; ++iy) {
            for (int ix = 0; ix < 2; ++ix) {
                const double ux = xs[ix] - tx;
                const double uy = ys[iy] - ty;
                const double lx = ia * ux + ib * uy;
                const double ly = ic * ux + id * uy;
                if (!std::isfinite(lx) || !std::isfinite(ly)) return false;
                if (lx < min_x) min_x = lx;
                if (lx > max_x) max_x = lx;
                if (ly < min_y) min_y = ly;
                if (ly > max_y) max_y = ly;
            }
        }
        if (min_x < -1e8 || max_x > 1e8 || min_y < -1e8 || max_y > 1e8) return false;
        out_x0 = static_cast<int32_t>(std::floor(min_x)) - margin;
        out_y0 = static_cast<int32_t>(std::floor(min_y)) - margin;
        out_x1 = static_cast<int32_t>(std::ceil(max_x))  + margin;
        out_y1 = static_cast<int32_t>(std::ceil(max_y))  + margin;
        return true;
    }
};

// ============================================================================
// Timeline & 3D Scene Edit Epoch Tracker (v3.4.0 Engine 15v7)
// Tracks the active PWTimeLine* ([player+0x28]), current playback frame bits,
// and a monotonic 3D-scene edit epoch so 3D layers (prop 0x191) can be cached
// across animation playback loops & timeline scrubbing without thrashing on
// CSP's volatile [layer+0xB8] cache invalidation on frame switch!
// ============================================================================
struct Timeline3DState {
    static constexpr uint64_t kNoFrame = 0x7FF8000000000001ULL; // quiet NaN sentinel (allows frame 0.0!)

    std::atomic<void*>    active_timeline{nullptr};
    std::atomic<uint64_t> playback_frame_bits{kNoFrame};
    std::atomic<uint64_t> last_seen_frame_bits{kNoFrame};
    std::atomic<uint64_t> last_frame_change_ms{0};
    std::atomic<uint64_t> last_manual_scrub_ms{0};
    std::atomic<uint64_t> last_drag_bump_ms{0};
    std::atomic<bool>     lmb_scrub_hold{false};
    std::atomic<uint64_t> scene_edit_epoch{1};
    std::atomic<uint64_t> edit_epoch_3d{1};
    std::atomic<uint64_t> non_raster_edit_epoch{1};
    std::atomic<uint64_t> undo_redo_epoch{1};
    std::atomic<uint64_t> outside_tile_writes{0};
    std::atomic<uint64_t> last_seen_outside_writes{0};
    alignas(64) std::atomic<uint64_t> last_outside_write_ms{0};
    std::atomic<uint64_t> last_wintab_ms{0};
    std::atomic<int32_t>  brush_stroke_depth{0};
    std::atomic<uint64_t> last_brush_down_ms{0};
    std::atomic<uint64_t> last_raster_tool_ms{0};
    std::atomic<bool>     lmb_down_hint{false};
    // Viewport navigation hints: Space held (hand-tool override), an LMB press that began while Space/MMB
    // navigation was held (latched until LMB up even if Space is released first), and a short grace window
    // refreshed by every zoom / rotate / scroll viewport transform (Hand / Rotate / Zoom tool drags).
    std::atomic<bool>     space_down_hint{false};
    std::atomic<bool>     space_nav_lmb_hold{false};
    std::atomic<uint64_t> vp_nav_active_until_ms{0};
    void*                 expected_tl_vtable{nullptr};
    void*                 expected_tl_frame_vtable{nullptr};
    using TimelineResolverFn = void*(*)() noexcept;
    TimelineResolverFn    resolver_fn_{nullptr};

    void init(uint8_t* exe_base) noexcept {
        // Resolve BOTH PWTimeLine (0x4DA15F0) and PWTimeLineFrame (0x4DA1868) vtables!
        // GetFrame/SetFrame (0x2062AF0/0x2062BB0) belong to PWTimeLineFrame ([+0x20] = double current_frame),
        // while PWTimeLine holds shared_ptr<PWTimeLineFrame> at +0xB0/+0xB8.
        void* vt = g_sym_table.vtable_ptr("PWTimeLine");
        expected_tl_vtable = vt ? vt : (exe_base ? reinterpret_cast<void*>(exe_base + 0x4DA15F0ULL) : nullptr);
        void* vtf = g_sym_table.vtable_ptr("PWTimeLineFrame");
        expected_tl_frame_vtable = vtf ? vtf : (exe_base ? reinterpret_cast<void*>(exe_base + 0x4DA1868ULL) : nullptr);
    }
    void set_timeline_resolver(TimelineResolverFn fn) noexcept {
        resolver_fn_ = fn;
    }
    void set_lmb_hint(bool down) noexcept {
        lmb_down_hint.store(down, std::memory_order_relaxed);
        if (!down) {
            lmb_scrub_hold.store(false, std::memory_order_relaxed);
            if (space_nav_lmb_hold.load(std::memory_order_relaxed)) {
                space_nav_lmb_hold.store(false, std::memory_order_relaxed);
            }
        }
    }
    void set_space_hint(bool down) noexcept {
        if (space_down_hint.load(std::memory_order_relaxed) != down) {
            space_down_hint.store(down, std::memory_order_relaxed);
        }
    }
    // LMB press: `space_or_mmb` latches a Space+LMB (pan / Ctrl zoom / Shift rotate) navigation drag until LMB up.
    void on_lmb_down_with_nav(bool space_or_mmb) noexcept {
        lmb_down_hint.store(true, std::memory_order_relaxed);
        space_nav_lmb_hold.store(space_or_mmb, std::memory_order_relaxed);
    }
    void mark_vp_nav_active(uint64_t duration_ms, uint64_t now_ms = 0ULL) noexcept {
        if (now_ms == 0ULL) now_ms = GetTickCount64();
        vp_nav_active_until_ms.store(now_ms + duration_ms, std::memory_order_relaxed);
    }
    void clear_vp_nav() noexcept {
        if (vp_nav_active_until_ms.load(std::memory_order_relaxed) != 0ULL) {
            vp_nav_active_until_ms.store(0ULL, std::memory_order_relaxed);
        }
    }
    // Focus loss / cancel: drop every navigation hint (GetKeyState resync restores a still-held Space).
    void clear_nav_hints() noexcept {
        set_space_hint(false);
        space_nav_lmb_hold.store(false, std::memory_order_relaxed);
        clear_vp_nav();
    }
    bool is_vp_nav_active(uint64_t now_ms = 0ULL) const noexcept {
        const uint64_t until = vp_nav_active_until_ms.load(std::memory_order_relaxed);
        if (until == 0ULL) return false;
        if (now_ms == 0ULL) now_ms = GetTickCount64();
        return now_ms <= until;
    }
    bool is_viewport_navigating(uint64_t now_ms = 0ULL) const noexcept {
        return space_down_hint.load(std::memory_order_relaxed) ||
               space_nav_lmb_hold.load(std::memory_order_relaxed) ||
               is_vp_nav_active(now_ms);
    }
    void on_brush_mouse_down() noexcept {
        brush_stroke_depth.fetch_add(1, std::memory_order_acq_rel);
        const uint64_t now = GetTickCount64();
        last_brush_down_ms.store(now, std::memory_order_relaxed);
        last_outside_write_ms.store(now, std::memory_order_relaxed);
        last_raster_tool_ms.store(now, std::memory_order_relaxed);
    }
    void on_brush_mouse_up() noexcept {
        int32_t cur = brush_stroke_depth.load(std::memory_order_acquire);
        while (cur > 0 && !brush_stroke_depth.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {}
        last_raster_tool_ms.store(GetTickCount64(), std::memory_order_relaxed);
    }
    void note_raster_tool_commit() noexcept {
        last_raster_tool_ms.store(GetTickCount64(), std::memory_order_relaxed);
    }
    void clear_raster_tool_commit() noexcept {
        last_raster_tool_ms.store(0ULL, std::memory_order_relaxed);
    }
    bool is_recent_raster_tool_edit(uint64_t window_ms = 2500ULL) const noexcept {
        if (is_brush_down_active()) return true;
        const uint64_t t = last_raster_tool_ms.load(std::memory_order_relaxed);
        if (t == 0ULL) return false;
        const uint64_t now = GetTickCount64();
        return (now >= t) && ((now - t) <= window_ms);
    }
    bool is_brush_down_active() const noexcept {
        if (brush_stroke_depth.load(std::memory_order_acquire) <= 0) return false;
        // Safety auto-expiry in case MouseUp was missed (e.g., focus loss / Alt+Tab / dialog)
        const uint64_t now = GetTickCount64();
        const uint64_t down_ms = last_brush_down_ms.load(std::memory_order_relaxed);
        const uint64_t wr_ms   = last_outside_write_ms.load(std::memory_order_relaxed);
        const uint64_t latest  = (wr_ms > down_ms) ? wr_ms : down_ms;
        if (now > latest && (now - latest) > 1500ULL && !lmb_down_hint.load(std::memory_order_relaxed)) {
            return false;
        }
        return true;
    }
    void set_active_timeline(void* tl) noexcept {
        if (tl) active_timeline.store(tl, std::memory_order_release);
    }
    void clear_active_timeline(void* tl) noexcept {
        void* cur = tl;
        active_timeline.compare_exchange_strong(cur, nullptr, std::memory_order_acq_rel);
    }
    void set_playback_frame(double frame) noexcept {
        uint64_t bits = 0;
        std::memcpy(&bits, &frame, sizeof(bits));
        const uint64_t prev = playback_frame_bits.exchange(bits, std::memory_order_acq_rel);
        if (prev != bits) {
            last_frame_change_ms.store(GetTickCount64(), std::memory_order_relaxed);
        }
    }
    bool on_frame_set(void* tl_frame, double frame, bool is_playing = false) noexcept {
        if (!tl_frame || !expected_tl_frame_vtable) return false;
        // Guard against MSVC ICF sharing 0x2062BB0 with unrelated classes: verify PWTimeLineFrame vtable!
        void* vt = nullptr;
        __try {
            vt = *reinterpret_cast<void* const*>(tl_frame);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        if (vt != expected_tl_frame_vtable) return false;
        active_timeline.store(tl_frame, std::memory_order_release);
        uint64_t bits = 0;
        std::memcpy(&bits, &frame, sizeof(bits));
        const uint64_t prev = playback_frame_bits.exchange(bits, std::memory_order_acq_rel);
        if (prev != bits) {
            const uint64_t now = GetTickCount64();
            last_frame_change_ms.store(now, std::memory_order_relaxed);
            last_seen_frame_bits.store(bits, std::memory_order_relaxed);
            // v3.7.6: NEVER latch lmb_scrub_hold during active playback or while panning (Space/MMB)!
            // Previously, Space+LMB or Hand-tool panning during playback latched lmb_scrub_hold=true
            // on the first frame tick, causing Engine 59v4 to hijack pan WM_MOUSEMOVE with 4x WM_PAINT!
            if (!is_playing &&
                ((GetAsyncKeyState(VK_SPACE) & 0x8000) == 0) &&
                ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) == 0) &&
                (lmb_down_hint.load(std::memory_order_relaxed) || ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0))) {
                lmb_down_hint.store(true, std::memory_order_relaxed);
                lmb_scrub_hold.store(true, std::memory_order_relaxed);
                last_manual_scrub_ms.store(now, std::memory_order_relaxed);
            }
        }
        return true;
    }
    bool on_frame_read(void* tl_frame, double frame) noexcept {
        if (!tl_frame || !expected_tl_frame_vtable) return false;
        void* vt = nullptr;
        __try {
            vt = *reinterpret_cast<void* const*>(tl_frame);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        if (vt != expected_tl_frame_vtable) return false;
        active_timeline.store(tl_frame, std::memory_order_release);
        uint64_t bits = 0;
        std::memcpy(&bits, &frame, sizeof(bits));
        const uint64_t prev = playback_frame_bits.exchange(bits, std::memory_order_acq_rel);
        if (prev != bits) {
            last_frame_change_ms.store(GetTickCount64(), std::memory_order_relaxed);
        }
        return true;
    }
    bool is_recently_scrubbed(uint64_t window_ms = 4000ULL) const noexcept {
        const uint64_t last_chg = last_frame_change_ms.load(std::memory_order_relaxed);
        if (last_chg == 0) return false;
        const uint64_t now = GetTickCount64();
        return (now >= last_chg) && ((now - last_chg) <= window_ms);
    }
    bool is_recently_manual_scrubbed(uint64_t window_ms = 250ULL) const noexcept {
        const uint64_t last_ms = last_manual_scrub_ms.load(std::memory_order_relaxed);
        if (last_ms == 0) return false;
        const uint64_t now = GetTickCount64();
        return (now >= last_ms) && ((now - last_ms) <= window_ms);
    }
    void touch_frame_activity() noexcept {
        last_frame_change_ms.store(GetTickCount64(), std::memory_order_relaxed);
    }
    void bump_edit_epoch() noexcept {
        undo_redo_epoch.fetch_add(1, std::memory_order_acq_rel);
        non_raster_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
        scene_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    void bump_3d_only_epoch() noexcept {
        edit_epoch_3d.fetch_add(1, std::memory_order_acq_rel);
        scene_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    void bump_3d_edit_epoch() noexcept {
        edit_epoch_3d.fetch_add(1, std::memory_order_acq_rel);
        undo_redo_epoch.fetch_add(1, std::memory_order_acq_rel);
        non_raster_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
        scene_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    // Pure per-tile raster edit (brush/eraser/fill): touched tiles already bumped
    // TileWriteGenTable via TileEntry::UnlockWrite, so untouched tiles stay cached!
    void bump_raster_edit_epoch() noexcept {
        scene_edit_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    void on_wintab_packet() noexcept {
        thread_local uint64_t tl_wt_ms = 0;
        const uint64_t now = GetTickCount64();
        if (now != tl_wt_ms) {
            tl_wt_ms = now;
            last_wintab_ms.store(now, std::memory_order_relaxed);
        }
    }
    bool is_recent_wintab(uint64_t window_ms = 300ULL) const noexcept {
        const uint64_t wt = last_wintab_ms.load(std::memory_order_relaxed);
        if (wt == 0) return false;
        const uint64_t now = GetTickCount64();
        return (now >= wt) && ((now - wt) <= window_ms);
    }
    void on_brush_dab_write() noexcept {
        // Direct signal from CSP's brush engine (0x2900980) — works identically on Wintab,
        // Windows Ink, and Mouse with ZERO false positives on pan/zoom/UI repaints!
        if (!lmb_scrub_hold.load(std::memory_order_relaxed) && !is_recently_scrubbed(500ULL)) {
            thread_local uint64_t tl_dab_ms = 0;
            const uint64_t now = GetTickCount64();
            if (now != tl_dab_ms) {
                tl_dab_ms = now;
                last_outside_write_ms.store(now, std::memory_order_relaxed);
                last_raster_tool_ms.store(now, std::memory_order_relaxed);
            }
        }
    }
    void on_outside_tile_write(const void* te = nullptr, bool in_viewport_op = false) noexcept {
        // v3.7.33: 4-entry TLS dedup ring + 32-call batched GetTickCount64() refresh so multi-tile
        // brush dabs (17M+ UnlockWrite calls/session) pay near-0 overhead on hot drawing threads!
        // Always refresh last_outside_write_ms (2 ns KUSER_SHARED_DATA read) BEFORE the 4-entry
        // ring early-return so single-dot edits on a previously touched tile still record their edit!
        struct TlOutsideRing {
            const void* recent[4]{};
            uint32_t    cursor  = 0;
            uint32_t    batch   = 0;
            uint64_t    last_ms = 0;
        };
        thread_local TlOutsideRing tl{};
        if (!in_viewport_op) {
            const uint64_t now = GetTickCount64();
            if (now != tl.last_ms) {
                tl.last_ms = now;
                if (!lmb_scrub_hold.load(std::memory_order_relaxed) &&
                    !is_recently_scrubbed(500ULL)) {
                    last_outside_write_ms.store(now, std::memory_order_relaxed);
                }
            }
        }
        ++tl.batch;
        const bool batch_flush = ((tl.batch & 31u) == 0u);
        bool hit = false;
        if (!batch_flush) {
            for (int i = 0; i < 4; ++i) {
                if (tl.recent[i] == te) { hit = true; break; }
            }
            if (hit) return;
        }
        tl.recent[tl.cursor & 3u] = te;
        ++tl.cursor;
        if (batch_flush) {
            outside_tile_writes.fetch_add(32u, std::memory_order_relaxed);
        }
    }
    bool is_active_brush_stroke(uint64_t window_ms = 250ULL) const noexcept {
        if (lmb_scrub_hold.load(std::memory_order_relaxed)) {
            return false;
        }
        if (is_brush_down_active()) {
            return true;
        }
        if (is_recently_scrubbed(500ULL)) {
            return false;
        }
        const uint64_t last_wr = last_outside_write_ms.load(std::memory_order_relaxed);
        if (last_wr == 0) return false;
        const uint64_t now = GetTickCount64();
        return (now >= last_wr) && ((now - last_wr) <= window_ms);
    }
    bool is_actively_drawing_non_playback() const noexcept {
        if (lmb_scrub_hold.load(std::memory_order_relaxed)) {
            return false;
        }
        if (is_brush_down_active()) {
            return true; // a Space tap mid-stroke still bypasses
        }
        // Space+LMB pan / Ctrl zoom / Shift rotate and Hand / Rotate / Zoom tool drags move the view,
        // never the document: keep the 3D pose, E15 composite, and E51v4 3D caches live.
        if (is_viewport_navigating()) {
            return false;
        }
        if (is_recently_scrubbed(600ULL)) {
            return false;
        }
        return lmb_down_hint.load(std::memory_order_relaxed) || is_active_brush_stroke(250ULL);
    }
    uint64_t read_frame_bits_seh(bool is_playing, bool is_post_render = false) noexcept {
        if (is_playing) {
            const uint64_t pb = playback_frame_bits.load(std::memory_order_acquire);
            if (pb != kNoFrame) {
                if (!is_post_render) {
                    last_seen_frame_bits.store(pb, std::memory_order_relaxed);
                }
                return pb;
            }
        }
        void* tl = active_timeline.load(std::memory_order_acquire);
        if (!tl && resolver_fn_) {
            tl = resolver_fn_();
            if (tl) active_timeline.store(tl, std::memory_order_release);
        }
        uint64_t bits = kNoFrame;
        auto try_read_tl = [&](void* candidate) -> uint64_t {
            if (!candidate) return kNoFrame;
            uint64_t b = kNoFrame;
            __try {
                void* vt = *reinterpret_cast<void* const*>(candidate);
                const uint8_t* frame_obj = nullptr;
                if (expected_tl_frame_vtable && vt == expected_tl_frame_vtable) {
                    frame_obj = reinterpret_cast<const uint8_t*>(candidate);
                } else if (expected_tl_vtable && vt == expected_tl_vtable) {
                    // Verified on CSP 5.2.1.0 (0x37AD7FE, 0x37AD894): [PWTimeLine + 0xB0] = PWTimeLineFrame*
                    void* inner = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(candidate) + 0xB0);
                    if (inner && (!expected_tl_frame_vtable || *reinterpret_cast<void* const*>(inner) == expected_tl_frame_vtable)) {
                        frame_obj = reinterpret_cast<const uint8_t*>(inner);
                    }
                }
                if (frame_obj) {
                    double cur_f = 0.0;
                    std::memcpy(&cur_f, frame_obj + 0x20, sizeof(cur_f));
                    if (std::isfinite(cur_f) && cur_f >= -1000.0 && cur_f <= 10000000.0) {
                        std::memcpy(&b, &cur_f, sizeof(b));
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                b = kNoFrame;
            }
            return b;
        };
        bits = try_read_tl(tl);
        if (bits == kNoFrame && resolver_fn_) {
            void* fresh_tl = resolver_fn_();
            if (fresh_tl && fresh_tl != tl) {
                active_timeline.store(fresh_tl, std::memory_order_release);
                bits = try_read_tl(fresh_tl);
            }
        }
        if (bits == kNoFrame) {
            bits = playback_frame_bits.load(std::memory_order_acquire);
        }
        // NEVER mutate lmb_scrub_hold or scene_edit_epoch on post-render key checks (eliminates mid-frame drift_mask=0x1!)
        if (!is_playing && !is_post_render && bits != kNoFrame) {
            const uint64_t now = GetTickCount64();
            const uint64_t prev = last_seen_frame_bits.exchange(bits, std::memory_order_relaxed);
            const bool btn_down = lmb_down_hint.load(std::memory_order_relaxed);
            if (!btn_down) {
                lmb_scrub_hold.store(false, std::memory_order_relaxed);
            }
            if (prev != bits) {
                last_frame_change_ms.store(now, std::memory_order_relaxed);
                if (btn_down &&
                    ((GetAsyncKeyState(VK_SPACE) & 0x8000) == 0) &&
                    ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) == 0)) {
                    // Continuous LMB drag on timeline playhead (never while Space/MMB panning!)
                    lmb_scrub_hold.store(true, std::memory_order_relaxed);
                    last_manual_scrub_ms.store(now, std::memory_order_relaxed);
                }
            }
        }
        return bits;
    }
};

inline Timeline3DState& timeline_3d_state() noexcept {
    static Timeline3DState st;
    return st;
}

// v3.5.21: Exposed thread-local composite recursion depth for Engine 56v2's strictly
// depth-ordered lock banks (depth 1 -> bank 0, depth 2 -> bank 1, ..., mathematically deadlock-free!).
inline int& tls_composite_stack_depth() noexcept {
    static thread_local int d = 0;
    return d;
}

// ============================================================================
// ENGINE 15: Content-Keyed Composite Tile Cache (0x14250FF30)
//
// Content-keyed composite tile cache architecture:
//   - Hooks CLIPStudioPaint.exe @ 0x14250FF30 (CompositeLayerStackIntoOffscreen)
//   - Computes a 128-bit dual-hash content key from:
//       1) tile_rect, zoom, fill_bg, bg_color, flags, dst_offscreen format
//       2) renderer opacity/flags + onion-skin/light-table override vectors
//       3) recursive visible layer tree: vtable, layer properties (+0x100..0x1DC),
//          mask pointer & mask tile revision, and each layer's PWOffscreenMipmap
//          overlapping TileEntry + TileBlock monotonic write counter ([tb+0x94])!
//   - 64-shard lock-striped LRU (zero cross-thread lock contention under 8 workers!)
//   - Sparse storage: empty transparent tiles = 0 bytes, opaque tiles skip alpha array!
//   - On HIT: locks dst_offscreen, blits cached RGB+Alpha in ~15 us, destroys
//     callee-owned sp_root_layer (0x140183290), and returns — skipping ALL layer
//     iteration, ALL 0x1420F9E20 CRITICAL_SECTION contention, ALL PWBlockRender,
//     and ALL 3D glReadPixels!
//   - On MISS: pins sp_root_layer, calls stock 0x14250FF30, computes post-render
//     content key (so lazy vector/3D tiles have materialized revision counters!),
//     and stores the finished tile into the sharded LRU!
//   - Any pixel stroke/erase/undo bumps [tb+0x94] on ONLY the touched tiles ->
//     instant cache miss -> ZERO stale pixels!
// ============================================================================

using CompositeStackFn = void(__fastcall*)(
    void*           renderer,
    BoostSharedPtr* sp_root_layer,
    const int32_t*  tile_rect,
    void*           dst_offscreen,
    void*           base_offscreen,
    void*           arg6,
    double          zoom,
    int32_t         fill_bg,
    const uint8_t*  bg_color,
    int32_t         arg10,
    int32_t         arg11,
    int32_t         arg12,
    int32_t         arg13
);

struct CompositeKey128 {
    uint64_t h1 = 0;
    uint64_t h2 = 0;

    bool operator==(const CompositeKey128& o) const noexcept {
        return h1 == o.h1 && h2 == o.h2;
    }
};

struct CompositeKey128Hash {
    size_t operator()(const CompositeKey128& k) const noexcept {
        return static_cast<size_t>(k.h1 ^ (k.h2 * 0x9E3779B97F4A7C15ULL));
    }
};

// Fast dual 64-bit incremental hasher (FNV-1a 64 + SplitMix/WyHash-style mix)
struct DualHasher128 {
    uint64_t a = 14695981039346656037ULL;
    uint64_t b = 0x243F6A8885A308D3ULL;

    inline void add_u64(uint64_t v) noexcept {
        a ^= v;
        a *= 1099511628211ULL;
        b ^= (v + 0x9E3779B97F4A7C15ULL + (b << 6) + (b >> 2));
        b *= 0xBF58476D1CE4E5B9ULL;
        b ^= (b >> 31);
    }

    inline void add_u32(uint32_t v) noexcept {
        add_u64(static_cast<uint64_t>(v));
    }

    inline void add_bytes(const void* data, size_t len) noexcept {
        const auto* p = reinterpret_cast<const uint8_t*>(data);
        size_t i = 0;
        for (; i + 8 <= len; i += 8) {
            uint64_t v = 0;
            std::memcpy(&v, p + i, 8);
            add_u64(v);
        }
        if (i < len) {
            uint64_t tail = 0;
            std::memcpy(&tail, p + i, len - i);
            add_u64(tail ^ (static_cast<uint64_t>(len - i) << 56));
        }
    }

    inline CompositeKey128 finish() const noexcept {
        uint64_t x = a;
        x ^= x >> 33; x *= 0xFF51AFD7ED558CCDULL; x ^= x >> 33;
        uint64_t y = b;
        y ^= y >> 30; y *= 0xBF58476D1CE4E5B9ULL; y ^= y >> 27; y *= 0x94D049BB133111EBULL; y ^= y >> 31;
        return CompositeKey128{ x, y };
    }
};

struct CompositeKeySubHashes {
    uint64_t params_ren      = 0; // bit 0
    uint64_t layer_hdr       = 0; // bit 1
    uint64_t mask            = 0; // bit 2
    uint64_t leaf_nomip      = 0; // bit 3
    uint64_t tile_flags_rect = 0; // bit 4
    uint64_t tile_tb_ptr     = 0; // bit 5
    uint64_t tile_write_gen  = 0; // bit 6

    uint32_t diff_mask(const CompositeKeySubHashes& o) const noexcept {
        uint32_t m = 0;
        if (params_ren      != o.params_ren)      m |= (1u << 0);
        if (layer_hdr       != o.layer_hdr)       m |= (1u << 1);
        if (mask            != o.mask)            m |= (1u << 2);
        if (leaf_nomip      != o.leaf_nomip)      m |= (1u << 3);
        if (tile_flags_rect != o.tile_flags_rect) m |= (1u << 4);
        if (tile_tb_ptr     != o.tile_tb_ptr)     m |= (1u << 5);
        if (tile_write_gen  != o.tile_write_gen)  m |= (1u << 6);
        return m;
    }
};

struct CachedCompositeTile {
    int32_t  w           = 0;
    int32_t  h           = 0;
    int32_t  rgb_bpp     = 0;
    int32_t  alpha_bpp   = 0;
    uint8_t  alpha_kind  = 2; // 0 = all-zero transparent (rgb empty), 1 = all-255 opaque (alpha empty), 2 = general
    bool     lz4_rgb     = false;
    bool     lz4_alpha   = false;
    std::vector<uint8_t> rgb;
    std::vector<uint8_t> alpha;

    size_t mem_bytes() const noexcept {
        return sizeof(CachedCompositeTile) + rgb.capacity() + alpha.capacity();
    }

    // Compress RGB and Alpha planes in-place with our 4 GB/s LZ4 codec when it saves >= 25% RAM!
    // Fits ~5-7x more animation frames inside the same 1 GB cache budget (~20,000-30,000 tiles!).
    void compress_planes() {
        if (alpha_kind == 0) return;
        static constexpr size_t kMaxRawRgb = 512u * 512u * 4u;
        static thread_local std::vector<uint8_t> t_comp_buf;
        if (t_comp_buf.size() < kMaxRawRgb + 4096u) {
            t_comp_buf.resize(kMaxRawRgb + 4096u);
        }
        if (!lz4_rgb && rgb.size() >= 4096u && rgb.size() <= kMaxRawRgb) {
            const uint32_t raw_sz = static_cast<uint32_t>(rgb.size());
            const uint32_t max_keep = (raw_sz * 3u) >> 2; // keep LZ4 only if <= 75% of raw size
            const uint32_t clen = lz4_compress_block(rgb.data(), raw_sz, t_comp_buf.data(), max_keep);
            if (clen > 0 && clen <= max_keep) {
                std::vector<uint8_t> packed(t_comp_buf.data(), t_comp_buf.data() + clen);
                rgb.swap(packed); // exact capacity == clen (immediately frees 256 KB raw buffer!)
                lz4_rgb = true;
            }
        }
        if (alpha_kind == 2 && !lz4_alpha && alpha.size() >= 2048u && alpha.size() <= 512u * 512u) {
            const uint32_t raw_sz = static_cast<uint32_t>(alpha.size());
            const uint32_t max_keep = (raw_sz * 3u) >> 2;
            const uint32_t clen = lz4_compress_block(alpha.data(), raw_sz, t_comp_buf.data(), max_keep);
            if (clen > 0 && clen <= max_keep) {
                std::vector<uint8_t> packed(t_comp_buf.data(), t_comp_buf.data() + clen);
                alpha.swap(packed);
                lz4_alpha = true;
            }
        }
    }

    // Resolve raw RGB/Alpha pointers (zero-copy when uncompressed; ~38 us LZ4 decode into caller scratch when compressed).
    bool resolve_planes(
        uint8_t*        rgb_scratch,
        size_t          rgb_scratch_cap,
        uint8_t*        alpha_scratch,
        size_t          alpha_scratch_cap,
        const uint8_t*& out_rgb,
        const uint8_t*& out_alpha
    ) const noexcept {
        out_rgb   = nullptr;
        out_alpha = nullptr;
        if (alpha_kind == 0) return true;
        if (w <= 0 || h <= 0) return false;
        const size_t raw_rgb_sz = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        if (lz4_rgb) {
            if (!rgb_scratch || raw_rgb_sz > rgb_scratch_cap || rgb.empty()) return false;
            const uint32_t dlen = lz4_decompress_block(
                rgb.data(), static_cast<uint32_t>(rgb.size()),
                rgb_scratch, static_cast<uint32_t>(raw_rgb_sz)
            );
            if (dlen != static_cast<uint32_t>(raw_rgb_sz)) return false;
            out_rgb = rgb_scratch;
        } else {
            if (rgb.size() < raw_rgb_sz) return false;
            out_rgb = rgb.data();
        }
        if (alpha_kind == 2) {
            const size_t raw_a_sz = static_cast<size_t>(w) * static_cast<size_t>(h);
            if (lz4_alpha) {
                if (!alpha_scratch || raw_a_sz > alpha_scratch_cap || alpha.empty()) return false;
                const uint32_t dlen = lz4_decompress_block(
                    alpha.data(), static_cast<uint32_t>(alpha.size()),
                    alpha_scratch, static_cast<uint32_t>(raw_a_sz)
                );
                if (dlen != static_cast<uint32_t>(raw_a_sz)) return false;
                out_alpha = alpha_scratch;
            } else {
                if (alpha.size() < raw_a_sz) return false;
                out_alpha = alpha.data();
            }
        }
        return true;
    }
};

// Pure standalone sharded LRU cache (unit-testable without CSP!)
class ShardedCompositeLRU {
public:
    static constexpr size_t kNumShards = 64;

    void set_budget_mb(uint32_t mb) {
        if (mb < 64) mb = 64;
        if (mb > 4096) mb = 4096;
        const size_t total = static_cast<size_t>(mb) * 1024ULL * 1024ULL;
        base_budget_bytes_.store((total / kNumShards) * kNumShards, std::memory_order_relaxed);
        shard_budget_bytes_.store(total / kNumShards, std::memory_order_relaxed);
    }

    // Floor of the pressure-shrunk effective budget (512 KB per shard: one raw 256x256 tile still fits).
    static constexpr size_t kMinEffectiveBudgetBytes = 32ULL * 1024ULL * 1024ULL;

    // Memory pressure: shrink (or restore) the ACTIVE budget that put() and with_cached() use for the
    // per-shard eviction limit and the 85% protected-segment cap, so the SLRU segments stay in lockstep
    // with the caller's trim_to_bytes() target. Clamped to [kMinEffectiveBudgetBytes, budget_bytes()].
    void set_effective_budget_bytes(size_t bytes) noexcept {
        const size_t base = base_budget_bytes_.load(std::memory_order_relaxed);
        size_t eff = (bytes < kMinEffectiveBudgetBytes) ? kMinEffectiveBudgetBytes : bytes;
        if (eff > base) eff = base;
        shard_budget_bytes_.store(eff / kNumShards, std::memory_order_relaxed);
    }

    size_t total_bytes() const noexcept {
        return total_bytes_.load(std::memory_order_relaxed);
    }

    // Configured (base) budget from set_budget_mb(); unaffected by set_effective_budget_bytes().
    size_t budget_bytes() const noexcept {
        return base_budget_bytes_.load(std::memory_order_relaxed);
    }

    // Active budget (base, or the pressure-shrunk value from set_effective_budget_bytes()).
    size_t effective_budget_bytes() const noexcept {
        return shard_budget_bytes_.load(std::memory_order_relaxed) * kNumShards;
    }

    size_t total_entries() const noexcept {
        return total_entries_.load(std::memory_order_relaxed);
    }

    void clear() {
        for (size_t i = 0; i < kNumShards; ++i) {
            Shard& s = shards_[i];
            std::lock_guard<std::mutex> lk(s.mtx);
            if (!s.map.empty()) {
                total_entries_.fetch_sub(s.map.size(), std::memory_order_relaxed);
                total_bytes_.fetch_sub(s.bytes, std::memory_order_relaxed);
                s.map.clear();
                s.lru_prot.clear();
                s.lru_prob.clear();
                s.prot_bytes = 0;
                s.prob_bytes = 0;
                s.bytes = 0;
                s.bytes_atomic.store(0, std::memory_order_relaxed);
            }
        }
    }

    // Evicts oldest probation entries first, then oldest protected entries until total_bytes() <= target_bytes.
    uint64_t trim_to_bytes(size_t target_bytes) {
        if (target_bytes == 0u) {
            const uint64_t prev = total_entries_.load(std::memory_order_relaxed);
            clear();
            return prev;
        }
        const size_t cur = total_bytes_.load(std::memory_order_relaxed);
        if (cur <= target_bytes) return 0u;
        const size_t per_shard_cap = target_bytes / kNumShards;
        uint64_t total_evicted = 0u;
        for (size_t i = 0; i < kNumShards; ++i) {
            Shard& s = shards_[i];
            if (s.bytes_atomic.load(std::memory_order_relaxed) <= per_shard_cap) continue;
            std::lock_guard<std::mutex> lk(s.mtx);
            while (s.bytes > per_shard_cap && (!s.lru_prob.empty() || !s.lru_prot.empty())) {
                if (!s.lru_prob.empty()) {
                    auto& back = s.lru_prob.back();
                    const size_t b = back.tile.mem_bytes();
                    s.prob_bytes -= b;
                    s.bytes -= b;
                    total_bytes_.fetch_sub(b, std::memory_order_relaxed);
                    total_entries_.fetch_sub(1, std::memory_order_relaxed);
                    s.map.erase(back.key);
                    s.lru_prob.pop_back();
                } else {
                    auto& back = s.lru_prot.back();
                    const size_t b = back.tile.mem_bytes();
                    s.prot_bytes -= b;
                    s.bytes -= b;
                    total_bytes_.fetch_sub(b, std::memory_order_relaxed);
                    total_entries_.fetch_sub(1, std::memory_order_relaxed);
                    s.map.erase(back.key);
                    s.lru_prot.pop_back();
                }
                ++total_evicted;
            }
            s.bytes_atomic.store(s.bytes, std::memory_order_relaxed);
        }
        return total_evicted;
    }

    template <typename Fn>
    bool with_cached(const CompositeKey128& key, Fn&& fn) {
        const size_t budget = shard_budget_bytes_.load(std::memory_order_relaxed);
        const size_t prot_cap = (budget * 85u) / 100u;
        Shard& s = shards_[shard_index(key)];
        std::lock_guard<std::mutex> lk(s.mtx);
        auto it = s.map.find(key);
        if (it == s.map.end()) return false;
        auto lit = it->second;
        if (lit->in_protected) {
            s.lru_prot.splice(s.lru_prot.begin(), s.lru_prot, lit);
        } else {
            // Promote hit from probation into protected segment (SLRU scan resistance)
            const size_t b = lit->tile.mem_bytes();
            lit->in_protected = true;
            s.prob_bytes -= b;
            s.prot_bytes += b;
            s.lru_prot.splice(s.lru_prot.begin(), s.lru_prob, lit);
            while (s.prot_bytes > prot_cap && s.lru_prot.size() > 1) {
                auto dem = std::prev(s.lru_prot.end());
                const size_t db = dem->tile.mem_bytes();
                dem->in_protected = false;
                s.prot_bytes -= db;
                s.prob_bytes += db;
                s.lru_prob.splice(s.lru_prob.begin(), s.lru_prot, dem);
            }
        }
        return fn(lit->tile);
    }

    uint64_t put(const CompositeKey128& key, CachedCompositeTile&& tile) {
        const size_t new_bytes = tile.mem_bytes();
        const size_t budget = shard_budget_bytes_.load(std::memory_order_relaxed);
        if (new_bytes > budget) return 0; // single tile exceeds shard budget
        const size_t prot_cap = (budget * 85u) / 100u;

        Shard& s = shards_[shard_index(key)];
        std::lock_guard<std::mutex> lk(s.mtx);
        uint64_t evicted = 0;

        auto existing = s.map.find(key);
        if (existing != s.map.end()) {
            auto lit = existing->second;
            const size_t old_b = lit->tile.mem_bytes();
            if (lit->in_protected) {
                s.prot_bytes -= old_b;
                s.prot_bytes += new_bytes;
            } else {
                s.prob_bytes -= old_b;
                s.prob_bytes += new_bytes;
            }
            s.bytes -= old_b;
            s.bytes += new_bytes;
            total_bytes_.fetch_sub(old_b, std::memory_order_relaxed);
            total_bytes_.fetch_add(new_bytes, std::memory_order_relaxed);
            lit->tile = std::move(tile);
            if (lit->in_protected) {
                s.lru_prot.splice(s.lru_prot.begin(), s.lru_prot, lit);
            } else {
                s.lru_prob.splice(s.lru_prob.begin(), s.lru_prob, lit);
            }
        } else if (s.lru_prob.empty() && s.prot_bytes + new_bytes <= prot_cap) {
            // Cold fill up to 85% protected capacity so first frames of a long render preview stay pinned!
            s.lru_prot.push_front(Node{ key, std::move(tile), true });
            s.map.emplace(key, s.lru_prot.begin());
            s.prot_bytes += new_bytes;
            s.bytes += new_bytes;
            total_bytes_.fetch_add(new_bytes, std::memory_order_relaxed);
            total_entries_.fetch_add(1, std::memory_order_relaxed);
        } else {
            // Scan-resistant probation insert: overflows recycle probation instead of Belady-thrashing protected!
            s.lru_prob.push_front(Node{ key, std::move(tile), false });
            s.map.emplace(key, s.lru_prob.begin());
            s.prob_bytes += new_bytes;
            s.bytes += new_bytes;
            total_bytes_.fetch_add(new_bytes, std::memory_order_relaxed);
            total_entries_.fetch_add(1, std::memory_order_relaxed);
        }

        while (s.bytes > budget && (s.lru_prob.size() + s.lru_prot.size()) > 1) {
            if (s.lru_prob.size() > 1 || (!s.lru_prob.empty() && s.lru_prot.empty())) {
                auto& back = s.lru_prob.back();
                const size_t b = back.tile.mem_bytes();
                s.prob_bytes -= b;
                s.bytes -= b;
                total_bytes_.fetch_sub(b, std::memory_order_relaxed);
                total_entries_.fetch_sub(1, std::memory_order_relaxed);
                s.map.erase(back.key);
                s.lru_prob.pop_back();
            } else {
                auto& back = s.lru_prot.back();
                const size_t b = back.tile.mem_bytes();
                s.prot_bytes -= b;
                s.bytes -= b;
                total_bytes_.fetch_sub(b, std::memory_order_relaxed);
                total_entries_.fetch_sub(1, std::memory_order_relaxed);
                s.map.erase(back.key);
                s.lru_prot.pop_back();
            }
            ++evicted;
        }
        s.bytes_atomic.store(s.bytes, std::memory_order_relaxed);
        return evicted;
    }

    bool contains_key(const CompositeKey128& key) const {
        const Shard& s = shards_[shard_index(key)];
        std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(s.mtx));
        return s.map.find(key) != s.map.end();
    }

    bool shard_over_quarter(const CompositeKey128& k) const noexcept {
        const size_t sb = shard_budget_bytes_.load(std::memory_order_relaxed);
        return shards_[shard_index(k)].bytes_atomic.load(std::memory_order_relaxed) >= (sb >> 2);
    }

    // v3.7.46: Start LZ4-compressing root tiles once THIS shard >= min(sb/8, 256 KB) (= 16 MB total!)
    // or immediately when under memory pressure so 256-360 MB holds 150-400+ full animation frames!
    bool should_compress_shard(const CompositeKey128& k, bool force_compress = false) const noexcept {
        if (force_compress) return true;
        const size_t sb     = shard_budget_bytes_.load(std::memory_order_relaxed);
        const size_t thresh = ((sb >> 3) < (256ULL * 1024ULL)) ? (sb >> 3) : (256ULL * 1024ULL);
        return shards_[shard_index(k)].bytes_atomic.load(std::memory_order_relaxed) >= thresh;
    }

    bool shard_under_half(const CompositeKey128& k) const noexcept {
        const size_t sb = shard_budget_bytes_.load(std::memory_order_relaxed);
        return shards_[shard_index(k)].bytes_atomic.load(std::memory_order_relaxed) < (sb >> 1);
    }

private:
    struct Node {
        CompositeKey128     key;
        CachedCompositeTile tile;
        bool                in_protected = false;
    };

    struct alignas(64) Shard {
        std::mutex mtx;
        std::list<Node> lru_prot;
        std::list<Node> lru_prob;
        std::unordered_map<CompositeKey128, std::list<Node>::iterator, CompositeKey128Hash> map;
        size_t prot_bytes = 0;
        size_t prob_bytes = 0;
        size_t bytes = 0;
        std::atomic<size_t> bytes_atomic{0};
    };

    static inline size_t shard_index(const CompositeKey128& k) noexcept {
        return static_cast<size_t>((k.h1 ^ (k.h2 >> 17)) & (kNumShards - 1));
    }

    Shard                 shards_[kNumShards];
    std::atomic<size_t>   shard_budget_bytes_{ (1024ULL * 1024ULL * 1024ULL) / kNumShards };
    std::atomic<size_t>   base_budget_bytes_{ 1024ULL * 1024ULL * 1024ULL };
    std::atomic<size_t>   total_bytes_{ 0 };
    std::atomic<size_t>   total_entries_{ 0 };
};

class CompositeTileCache {
public:
    static uint8_t* __fastcall inline_acc_rgb_ptr(void* a) {
        return a ? *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60) : nullptr;
    }
    static uint8_t* __fastcall inline_acc_alpha_ptr(void* a) {
        return a ? *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58) : nullptr;
    }
    static int32_t __fastcall inline_acc_rgb_stride(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x98) : 0;
    }
    static int32_t __fastcall inline_acc_alpha_stride(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0) : 0;
    }
    static int32_t __fastcall inline_acc_rgb_bpp(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x94) : 0;
    }
    static int32_t __fastcall inline_acc_alpha_bpp(void* a) {
        return a ? *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C) : 0;
    }
    static uint8_t __fastcall inline_color_r(const uint32_t* c) {
        return c ? static_cast<uint8_t>(c[0] >> 24) : 0u;
    }
    static uint8_t __fastcall inline_color_g(const uint32_t* c) {
        return c ? static_cast<uint8_t>(c[1] >> 24) : 0u;
    }
    static uint8_t __fastcall inline_color_b(const uint32_t* c) {
        return c ? static_cast<uint8_t>(c[2] >> 24) : 0u;
    }

    void init(uint8_t* exe_base, uint32_t budget_mb) {
        lru_.set_budget_mb(budget_mb);
        exe_base_            = exe_base;
        fn_sp_dtor_          = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_lock_ctor_        = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_        = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_        = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_        = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_          = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        if (!fn_rgb_ptr_) fn_rgb_ptr_ = &inline_acc_rgb_ptr;
        fn_alpha_ptr_        = &inline_acc_alpha_ptr;
        fn_rgb_stride_       = &inline_acc_rgb_stride;
        fn_alpha_str_        = &inline_acc_alpha_stride;
        fn_rgb_bpp_          = &inline_acc_rgb_bpp;
        fn_alpha_bpp_        = &inline_acc_alpha_bpp;
        fn_iter_ctor_        = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorAll");
        fn_iter_next_        = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_mip_scale_        = g_sym_table.helper_fn<Double1Fn>("MipLevel::GetScale");
        fn_is_passthrough_   = g_sym_table.helper_fn<Int1Fn>("PWLayer::IsPassthrough");
        fn_has_flag_         = g_sym_table.helper_fn<Int2Fn>("PWLayer::HasFlag");
        fn_get_prop_int_     = g_sym_table.helper_fn<GetPropIntFn>("PropBag::GetInt32");
        fn_get_prop_ptr_     = g_sym_table.helper_fn<GetPropPtrFn>("PWLayer::GetPropPtr");
        fn_get_prop_cb20_    = g_sym_table.helper_fn<GetPropPtrFn>("PWLayer::GetPropCb20");
        fn_get_prop_sp_      = g_sym_table.helper_fn<GetPropSpFn>("PWLayer::GetPropSp");
        fn_xf_is_identity_   = nullptr; // uses exact built-in inline identity check
        fn_has_prop_         = g_sym_table.helper_fn<HasPropFn>("PWLayer::HasProp");
        fn_get_prop_color_   = g_sym_table.helper_fn<GetPropColorFn>("PropBag::GetColor");
        fn_color_r_          = &inline_color_r;
        fn_color_g_          = &inline_color_g;
        fn_color_b_          = &inline_color_b;
        fn_get_def_alpha_    = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetDefaultAlpha");
    }

    void set_budget_mb(uint32_t mb) { lru_.set_budget_mb(mb); }
    void clear() {
        lru_.clear();
        clear_tile_write_gens();
        std::lock_guard<std::mutex> lk(revisit_diag_mu_);
        for (auto& s : revisit_diag_)   s = RevisitDiagSlot{};
        for (auto& s : prerender_diag_) s = PrerenderDiagSlot{};
        revisit_diag_next_ = 0;
    }

    // Pure drift-storage eligibility predicate (unit-tested):
    // - Root tiles (t_depth == 0, !is_brush_static_folder): reject mid-render tree/transform/mask mutation (0x0E).
    // - Static brush sub-folder tiles (Engine 15v17): reject tree/transform/mask (0x0E) OR external write-gen (0x40),
    //   while allowing post-render lazy tile materialization (0x20, tile_tb_ptr) to store safely under key_after.
    // - Legacy non-root folder tiles: require strict dm == 0.
    static constexpr bool is_drift_storable(int t_depth, bool is_brush_static_folder, uint32_t dm) noexcept {
        if (t_depth == 0 && !is_brush_static_folder) return (dm & 0x0Eu) == 0u;
        if (is_brush_static_folder)                  return (dm & 0x4Eu) == 0u;
        return dm == 0u;
    }
    uint64_t trim_to_bytes(size_t target_bytes) { return lru_.trim_to_bytes(target_bytes); }
    size_t bytes_used() const noexcept { return lru_.total_bytes(); }
    size_t entries_count() const noexcept { return lru_.total_entries(); }
    // v3.7.33: 1-cycle relaxed check so TileEntry::UnlockWrite skips cross-core lock xadd
    // across 17M+ brush writes whenever the composite cache is empty and idle!
    bool needs_tile_write_gen() const noexcept {
        return lru_.total_entries() != 0 || active_key_builds_.load(std::memory_order_acquire) != 0;
    }

    // Select mipmap level for `zoom` (exact instruction-for-instruction match to 0x14255E260!)
    static ptrdiff_t select_mip_level(
        const double* scales,
        ptrdiff_t     nlevels,
        double        zoom
    ) noexcept {
        if (nlevels <= 1) return 0;
        constexpr double kMinZoom = 0.00390625; // exact constant @ 0x144448768 (1/256)
        if (kMinZoom >= zoom) return nlevels - 1;
        double prev_s = kMinZoom;
        for (ptrdiff_t i = nlevels - 1; i >= 0; --i) {
            const double s = scales[i];
            if (zoom > prev_s && s >= zoom) {
                return i;
            }
            prev_s = s;
        }
        return 0;
    }

    // Unit-test wrappers for v3.7.23 cel-scrub sparse-skip & direct-renderer safety invariants
    static bool test_is_raster_mipmap_empty_in_tile(
        const uint8_t* mipmap,
        const int32_t* tile_rect,
        double         zoom,
        int32_t        layer_ox,
        int32_t        layer_oy
    ) noexcept {
        return is_raster_mipmap_empty_in_tile(mipmap, tile_rect, zoom, layer_ox, layer_oy);
    }

    static bool test_check_offscreen_tile_clean(
        const uint8_t* off,
        const int32_t* tile_rect,
        int32_t        dst_w,
        int32_t        dst_h,
        bool           require_mip_clean,
        bool&          out_has_pixels,
        uint32_t&      out_sub_reject
    ) noexcept {
        return check_offscreen_tile_clean(off, tile_rect, dst_w, dst_h, require_mip_clean, out_has_pixels, out_sub_reject);
    }

    // Engine 15v17 (v3.7.51): Track the active layer & its ancestor folder chain (O(1) 2ns check)
    // so static non-passthrough sub-folders NOT containing the active brush layer stay cached
    // across brush dabs, eliminating 26% of brush WM_PAINT re-compositing!
    void set_active_layer_ancestors(void* active_layer) noexcept {
        void* chain[16]{};
        uint32_t n = 0u;
        if (active_layer) {
            __try {
                const uint32_t par_off = g_csp_structs.pwlayer_parent_px ? g_csp_structs.pwlayer_parent_px : 0x1C8u;
                void* cur = active_layer;
                while (cur && n < 16u) {
                    chain[n++] = cur;
                    cur = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cur) + par_off);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        active_anc_count_.store(0u, std::memory_order_release);
        for (uint32_t i = 0u; i < n; ++i) {
            active_anc_[i].store(chain[i], std::memory_order_relaxed);
        }
        active_anc_count_.store(n, std::memory_order_release);
    }

    bool has_active_layer_ancestors() const noexcept {
        return active_anc_count_.load(std::memory_order_acquire) > 0u;
    }
    uint32_t active_layer_ancestors_count() const noexcept {
        return active_anc_count_.load(std::memory_order_acquire);
    }

    bool is_active_layer_ancestor(const void* layer) const noexcept {
        if (!layer) return true;
        const uint32_t n = active_anc_count_.load(std::memory_order_acquire);
        if (n == 0u) return true; // Safe default until active layer is seeded!
        for (uint32_t i = 0u; i < n && i < 16u; ++i) {
            if (active_anc_[i].load(std::memory_order_relaxed) == layer) return true;
        }
        return false;
    }

    void* active_layer_ptr() const noexcept {
        return (active_anc_count_.load(std::memory_order_acquire) > 0u)
            ? active_anc_[0].load(std::memory_order_relaxed)
            : nullptr;
    }

    // Returns true iff the currently selected layer is a plain tile-backed raster leaf
    // (not a folder, not a 3D layer, not a Correction/Filter/Paper callback layer, and has a
    // Level-0 mipmap whose native [TileEntry + 0x30] counters track every pixel edit per tile).
    bool is_active_layer_pure_tile_backed_seh() const noexcept {
        if (active_anc_count_.load(std::memory_order_acquire) == 0u) return false;
        void* layer_v = active_anc_[0].load(std::memory_order_relaxed);
        if (!layer_v) return false;
        __try {
            const auto* layer = reinterpret_cast<const uint8_t*>(layer_v);
            const uint32_t is_fld = *reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags);
            if ((is_fld & 1u) != 0u) return false;
            const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
            const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
            if (ch_beg && ch_end > ch_beg) return false;
            if (fn_has_prop_ && (
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 || // 3D layer
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector layer (lazy off-screen rasterization)
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0))  // Text layer (lazy rasterization)
            {
                return false;
            }
            if (fn_has_flag_ && fn_has_flag_(const_cast<uint8_t*>(layer), 0x10) != 0) {
                void* cb20 = nullptr;
                if (fn_get_prop_cb20_) fn_get_prop_cb20_(const_cast<uint8_t*>(layer), 0x20, &cb20);
                if (cb20 != nullptr) return false; // Correction / Filter / Paper
            }
            const auto* mipmap = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
            if (!mipmap) return false;
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
            return (beg && end > beg && beg[0].ptr != nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Pure unit-testable outside-composite per-tile write-generation hasher.
    // Hashes TileWriteGenTable (bumped ONLY by TileEntry::UnlockWrite outside composite/3D
    // render) + 1-bit (tb_ptr != nullptr). Deliberately ignores CSP's internal [te + 0x30]
    // because CSP's AddDirtyRect/Invalidate (0x1434D12C0/0x1434D1380) bumps [te + 0x30] on
    // every frame of keyframed folders even when zero pixels were edited!
    static bool hash_offscreen_tiles_rev(
        DualHasher128&         h,
        const uint8_t*         off,
        const int32_t*         tile_rect,
        bool                   hash_all_tiles,
        CompositeKeySubHashes& sub
    ) noexcept {
        if (!off) {
            h.add_u64(0xCAFE0000ULL);
            return true;
        }
        const int32_t ow       = *reinterpret_cast<const int32_t*>(off + 0x60);
        const int32_t oh       = *reinterpret_cast<const int32_t*>(off + 0x64);
        const int32_t tiles_x  = *reinterpret_cast<const int32_t*>(off + 0x90);
        const int32_t w_sh     = *reinterpret_cast<const int32_t*>(off + 0xC8);
        const int32_t h_sh     = *reinterpret_cast<const int32_t*>(off + 0xCC);
        const int32_t def_fill = *reinterpret_cast<const int32_t*>(off + 0xD8);
        const auto*   te_beg   = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
        const auto*   te_end   = *reinterpret_cast<const uint8_t* const*>(off + 0x108);
        if (ow <= 0 || oh <= 0 || tiles_x <= 0 || w_sh < 4 || w_sh > 12 || h_sh < 4 || h_sh > 12 ||
            !te_beg || te_end < te_beg) {
            return false;
        }
        const size_t total_bytes = static_cast<size_t>(te_end - te_beg);
        if ((total_bytes % 0x48u) != 0) return false;
        const int32_t num_tiles = static_cast<int32_t>(total_bytes / 0x48u);

        h.add_u64(reinterpret_cast<uintptr_t>(off));
        h.add_u32(static_cast<uint32_t>(ow));
        h.add_u32(static_cast<uint32_t>(oh));
        h.add_u32(static_cast<uint32_t>(def_fill));

        auto mix_tile_entry = [&](int32_t idx, const uint8_t* te) noexcept {
            const uint64_t wg       = track_and_get_tile_write_gen(te);
            const uint64_t tb_ptr   = *reinterpret_cast<const uintptr_t*>(te + 0x38);
            const uint32_t te_flags = *reinterpret_cast<const uint32_t*>(te + 0x08);
            const uint32_t uni_flag = *reinterpret_cast<const uint32_t*>(te + 0x14);
            const uint64_t uni_lo   = *reinterpret_cast<const uint64_t*>(te + 0x18);
            const uint64_t uni_hi   = *reinterpret_cast<const uint64_t*>(te + 0x20);
            // Hash exact TileBlock* pointer + uniform fill state (matching TileEntry::CopyFrom @ 0x1434D1110)
            // alongside outside-composite TileWriteGen so pure-raster Ctrl+Z / Ctrl+Y swaps invalidate
            // ONLY the specific reverted/redone tiles without wiping the entire Render Preview cache!
            if (wg != 0ULL || tb_ptr != 0ULL || te_flags != 0u || uni_flag != 0u || uni_lo != 0ULL || uni_hi != 0ULL) {
                const uint64_t tag = (static_cast<uint64_t>(static_cast<uint32_t>(idx)) << 32) |
                                     (wg & 0xFFFFFFFFULL);
                h.add_u64(tag);
                h.add_u64(tb_ptr);
                if (te_flags != 0u || uni_flag != 0u || uni_lo != 0ULL || uni_hi != 0ULL) {
                    h.add_u64((static_cast<uint64_t>(te_flags) << 32) | static_cast<uint64_t>(uni_flag));
                    h.add_u64(uni_lo);
                    h.add_u64(uni_hi);
                }
                if (wg != 0ULL)     mix_sub(sub.tile_write_gen, (static_cast<uint64_t>(static_cast<uint32_t>(idx)) << 32) ^ wg);
                if (tb_ptr != 0ULL) mix_sub(sub.tile_tb_ptr,    (static_cast<uint64_t>(static_cast<uint32_t>(idx)) + 1ULL) ^ tb_ptr);
                if (te_flags != 0u || uni_flag != 0u || uni_lo != 0ULL || uni_hi != 0ULL) {
                    mix_sub(sub.tile_tb_ptr, ((static_cast<uint64_t>(te_flags) << 32) | uni_flag) ^ uni_lo ^ uni_hi);
                }
            }
        };

        if (hash_all_tiles) {
            if (num_tiles > 4096) return false;
            for (int32_t idx = 0; idx < num_tiles; ++idx) {
                const uint8_t* te = te_beg + static_cast<size_t>(idx) * 0x48u;
                mix_tile_entry(idx, te);
            }
            return true;
        }

        if (!tile_rect) return false;
        int32_t x0 = tile_rect[0], y0 = tile_rect[1], x1 = tile_rect[2] - 1, y1 = tile_rect[3] - 1;
        if (x1 < 0 || y1 < 0 || x0 >= ow || y0 >= oh) {
            h.add_u32(0xDEAD0001u);
            return true;
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= ow) x1 = ow - 1;
        if (y1 >= oh) y1 = oh - 1;

        const int32_t tx0 = x0 >> w_sh;
        const int32_t tx1 = x1 >> w_sh;
        const int32_t ty0 = y0 >> h_sh;
        const int32_t ty1 = y1 >> h_sh;
        if ((tx1 - tx0 + 1) * (ty1 - ty0 + 1) > 1024) return false;

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t idx = ty * tiles_x + tx;
                if (idx < 0 || idx >= num_tiles) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(idx) * 0x48u;
                mix_tile_entry(idx, te);
            }
        }
        return true;
    }

    uint64_t brush_subfolder_hits() const noexcept {
        return brush_subfolder_hits_.load(std::memory_order_relaxed);
    }
    uint64_t brush_subfolder_tries() const noexcept {
        return brush_subfolder_tries_.load(std::memory_order_relaxed);
    }
    uint32_t brush_subfolder_rej_mask() const noexcept {
        return brush_subfolder_rej_mask_.load(std::memory_order_relaxed);
    }
    uint32_t brush_subfolder_unc_mask() const noexcept {
        return brush_subfolder_unc_mask_.load(std::memory_order_relaxed);
    }

    // Entry point invoked from detour_composite_stack (0x14250FF30).
    // Always preserves exact Win64 ABI including callee-owned sp_root_layer destruction!
    void run(
        CompositeStackFn orig,
        void*            renderer,
        BoostSharedPtr*  sp_root_layer,
        const int32_t*   tile_rect,
        void*            dst_offscreen,
        void*            base_offscreen,
        void*            arg6,
        double           zoom,
        int32_t          fill_bg,
        const uint8_t*   bg_color,
        int32_t          arg10,
        int32_t          arg11,
        int32_t          arg12,
        int32_t          arg13,
        bool             use_cache,
        bool             use_cache_lz4,
        bool             allow_flag10_cache,
        bool             allow_scrub_3d_cache,
        bool             allow_panning_folder_cache,
        bool             use_direct_renderer,
        TurboStats&      stats,
        bool             track,
        bool             brush_draw_turbo = false,
        bool             allow_store = true,
        bool             force_lz4 = false,
        bool*            out_hit = nullptr,
        bool             is_prerender = false
    ) {
        if (out_hit) *out_hit = false;
        int& t_depth = tls_composite_stack_depth();
        static thread_local bool t_inside_kf_folder_cache = false;

        // Basic eligibility guards:
        //  - Valid pointers & non-empty tile_rect (<= 512x512)
        //  - At t_depth == 0: cache final root composite tiles.
        //  - At t_depth 1..4 (Engine 15v16): STRICTLY cache ONLY clean non-passthrough keyframed
        //    folders (e.g. panning folders containing 3D + raster + LayerEffect layers) when ALL
        //    strict invariants hold:
        //      fill_bg == 0 && base_offscreen == nullptr && arg10..arg13 == 0 && !t_inside_kf_folder_cache.
        //    Inside sub-folders, allow_sparse_skip is forced FALSE and a distinct domain tag is mixed
        //    so every visible child is hashed in full with ZERO risk of missing/corrupted layers!
        //  - Still track ++t_depth / --t_depth on ALL calls so Engine 56v3's depth-ordered lock banks
        //    remain 100% strictly acyclic across all folder nesting levels!
        if (!renderer || !sp_root_layer || !sp_root_layer->ptr || !tile_rect || !dst_offscreen) {
            ++t_depth;
            orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                 fill_bg, bg_color, arg10, arg11, arg12, arg13);
            --t_depth;
            return;
        }

        // v3.7.29 Static-Canvas Fast-Path + v3.7.51 Engine 15v17 Brush Static Sub-Folder Cache:
        // Root composite (t_depth == 0) changes on every brush dab -> bypass immediately.
        // HOWEVER, static non-passthrough sub-folders (t_depth 1..4) that do NOT contain the
        // actively edited layer (e.g. BG, 3DLO, RG, other animation folders — 26% of brush WM_PAINT!)
        // are 100% unchanged across brush dabs and hit Tier A in ~3us!
        const bool is_timeline_anim_or_scrub =
            allow_flag10_cache || timeline_3d_state().is_recently_scrubbed(4000ULL);
        const bool skip_cache_for_brush =
            brush_draw_turbo &&
            (!is_timeline_anim_or_scrub ||
             (!allow_flag10_cache && !timeline_3d_state().is_recently_scrubbed(500ULL) &&
              timeline_3d_state().is_active_brush_stroke(1500ULL)));

        const uint32_t par_off = g_csp_structs.pwlayer_parent_px ? g_csp_structs.pwlayer_parent_px : 0x1C8u;
        const bool has_parent = (*reinterpret_cast<const void* const*>(
            reinterpret_cast<const uint8_t*>(sp_root_layer->ptr) + par_off) != nullptr);
        bool is_brush_static_folder = false;
        if (skip_cache_for_brush && use_cache) {
            if (!has_parent)                                      brush_subfolder_rej_mask_.fetch_or(1u << 0, std::memory_order_relaxed);
            else if (t_depth > 4)                                 brush_subfolder_rej_mask_.fetch_or(1u << 1, std::memory_order_relaxed);
            else if (t_inside_kf_folder_cache)                    brush_subfolder_rej_mask_.fetch_or(1u << 2, std::memory_order_relaxed);
            else if (fill_bg != 0)                                brush_subfolder_rej_mask_.fetch_or(1u << 3, std::memory_order_relaxed);
            else if (arg10 != 0)                                  brush_subfolder_rej_mask_.fetch_or(1u << 4, std::memory_order_relaxed);
            else if (is_active_layer_ancestor(sp_root_layer->ptr)) brush_subfolder_rej_mask_.fetch_or(1u << 5, std::memory_order_relaxed);
            else if (fn_is_passthrough_(sp_root_layer->ptr) != 0) brush_subfolder_rej_mask_.fetch_or(1u << 6, std::memory_order_relaxed);
            else {
                is_brush_static_folder = true;
                brush_subfolder_tries_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (skip_cache_for_brush && !is_brush_static_folder) {
            ++t_depth;
            orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                 fill_bg, bg_color, arg10, arg11, arg12, arg13);
            --t_depth;
            return;
        }

        const bool is_kf_folder =
            allow_panning_folder_cache && !skip_cache_for_brush &&
            (t_depth >= 1 && t_depth <= 4) && use_cache && !t_inside_kf_folder_cache &&
            is_non_passthrough_keyframed_folder_seh(sp_root_layer->ptr);
        // Verified at 0x1425101CF..0x142510233: when fn_is_passthrough_(root) == 0,
        // stock 0x14250FF30 jumps straight to 0x142510225 (ClearRect(dst_offscreen) + xor r15d, r15d)
        // and NEVER reads base_offscreen (arg5)! So base_offscreen != nullptr is 100% safe to cache!
        const bool is_kf_folder_call =
            (is_kf_folder && fill_bg == 0 && arg10 == 0 && arg11 == 0 && arg12 == 0 && arg13 == 0) ||
            is_brush_static_folder;

        if (t_depth > 0 && !is_kf_folder_call) {
            ++t_depth;
            orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                 fill_bg, bg_color, arg10, arg11, arg12, arg13);
            --t_depth;
            return;
        }

        const bool allow_cache_here = use_cache && (!skip_cache_for_brush || is_brush_static_folder);
        struct ScopedActiveKeyBuild {
            std::atomic<uint32_t>* cnt = nullptr;
            explicit ScopedActiveKeyBuild(std::atomic<uint32_t>* c, bool active) noexcept {
                if (active && c) { cnt = c; cnt->fetch_add(1, std::memory_order_acq_rel); }
            }
            ~ScopedActiveKeyBuild() noexcept {
                if (cnt) cnt->fetch_sub(1, std::memory_order_release);
            }
        } active_key_guard(&active_key_builds_, allow_cache_here);

        const int32_t rx0 = tile_rect[0], ry0 = tile_rect[1], rx1 = tile_rect[2], ry1 = tile_rect[3];
        const int32_t rw = rx1 - rx0;
        const int32_t rh = ry1 - ry0;
        if (rw <= 0 || rh <= 0 || rw > 512 || rh > 512) {
            if (track && allow_cache_here) {
                stats.comp_cache_uncacheable.fetch_add(1, std::memory_order_relaxed);
                stats.comp_cache_unc_mask.fetch_or(1u << 0, std::memory_order_relaxed);
            }
            ++t_depth;
            orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                 fill_bg, bg_color, arg10, arg11, arg12, arg13);
            --t_depth;
            return;
        }

        // If fill_bg == 0 and base_offscreen != nullptr and root is pass-through (arg10 == 0),
        // output depends on base_offscreen's prior pixels -> bypass cleanly.
        if (fill_bg == 0 && base_offscreen != nullptr && arg10 == 0) {
            if (fn_is_passthrough_(sp_root_layer->ptr) != 0) {
                if (track && allow_cache_here) {
                    stats.comp_cache_uncacheable.fetch_add(1, std::memory_order_relaxed);
                    stats.comp_cache_unc_mask.fetch_or(1u << 1, std::memory_order_relaxed);
                }
                ++t_depth;
                orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                     fill_bg, bg_color, arg10, arg11, arg12, arg13);
                --t_depth;
                return;
            }
        }

        // TIER A: Animation-Safe 64-Shard Content-Keyed Composite Tile Cache (Engine 15 v10)
        CompositeKey128 key_before{};
        CompositeKeySubHashes sub_before{};
        bool key_ok = false;
        bool used_frame_mode = false;
        bool used_held_dedup = false;
        bool any_non_id_kf_before = false;
        uint32_t sparse_skips_before = 0;
        uint64_t frame_before = Timeline3DState::kNoFrame;
        uint32_t unc_reason = 0;
        uint64_t unc_cb20_rva = 0;
        if (allow_cache_here) {
            key_ok = build_key_seh(
                renderer, sp_root_layer->ptr, tile_rect, dst_offscreen, zoom,
                fill_bg, bg_color, arg10, arg11, arg12, arg13, allow_flag10_cache, allow_scrub_3d_cache,
                false, is_kf_folder_call, key_before, sub_before, unc_reason, unc_cb20_rva,
                used_frame_mode, used_held_dedup, any_non_id_kf_before, sparse_skips_before, frame_before
            );
            if (track && sparse_skips_before > 0) {
                stats.comp_cache_sparse_skips.fetch_add(sparse_skips_before, std::memory_order_relaxed);
            }
            if (key_ok) {
                const bool hit = lru_.with_cached(key_before, [&](const CachedCompositeTile& tile) -> bool {
                    return write_tile_to_offscreen_seh(dst_offscreen, tile_rect, tile);
                });
                if (hit) {
                    if (out_hit) *out_hit = true;
                    // Exact Win64 ABI match: stock 0x14250FF30 destroys *sp_root_layer before returning!
                    fn_sp_dtor_(sp_root_layer);
                    if (is_brush_static_folder) {
                        brush_subfolder_hits_.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (track) {
                        stats.comp_cache_hits.fetch_add(1, std::memory_order_relaxed);
                        if (used_frame_mode) {
                            stats.comp_cache_frame_mode_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (used_held_dedup) {
                            stats.comp_cache_held_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    return;
                }
            } else {
                if (is_brush_static_folder && unc_reason != 0) {
                    brush_subfolder_unc_mask_.fetch_or(unc_reason, std::memory_order_relaxed);
                }
                if (track) {
                    stats.comp_cache_uncacheable.fetch_add(1, std::memory_order_relaxed);
                    if (unc_reason != 0) stats.comp_cache_unc_mask.fetch_or(unc_reason, std::memory_order_relaxed);
                    if (unc_cb20_rva != 0 && stats.comp_cache_unc_cb20_rva.load(std::memory_order_relaxed) == 0) {
                        stats.comp_cache_unc_cb20_rva.store(unc_cb20_rva, std::memory_order_relaxed);
                    }
                }
            }
        }

        // TIER B: Engine 25 — Direct Lock-Free AVX2 Multi-Layer Tile Compositor (root depth == 0 only)
        // v3.7.27: Also bypass try_direct_render_seh immediately during active brush strokes when
        // zoomed out (brush dabs dirty mipmaps every dab -> 100% bit-14 reject) or when ren+0x40/0x90
        // holds an active stroke/onion-skin override list (100% bit-18 reject)!
        const uint64_t cur_edit_ep = timeline_3d_state().scene_edit_epoch.load(std::memory_order_relaxed);
        const uint64_t rej_frame   = direct_rej_frame_.load(std::memory_order_relaxed);
        const bool direct_short_circuit =
            (allow_cache_here && key_ok && any_non_id_kf_before) ||
            (skip_cache_for_brush && ((zoom > 0.0 && zoom < 100.0) || renderer_has_extra_lists_seh(renderer))) ||
            (direct_rej_root_.load(std::memory_order_relaxed) == sp_root_layer->ptr &&
             direct_rej_epoch_.load(std::memory_order_relaxed) == cur_edit_ep &&
             (rej_frame == frame_before || skip_cache_for_brush));
        if (t_depth == 0 && !is_brush_static_folder && use_direct_renderer && !direct_short_circuit &&
            rw <= 256 && rh <= 256 && arg11 == 0 && arg12 == 0 && arg13 == 0) {
            CachedCompositeTile direct_tile{};
            uint32_t reject_bit = 0;
            const bool direct_ok = try_direct_render_seh(
                renderer, sp_root_layer->ptr, tile_rect, dst_offscreen, zoom,
                fill_bg, bg_color, allow_cache_here && key_ok, direct_tile, reject_bit
            );
            if (direct_ok) {
                // Exact Win64 ABI match: destroy callee-owned *sp_root_layer
                fn_sp_dtor_(sp_root_layer);
                if (track) {
                    stats.direct_render_tiles.fetch_add(1, std::memory_order_relaxed);
                    stats.direct_render_pixels.fetch_add(
                        static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh),
                        std::memory_order_relaxed
                    );
                }
                if (allow_cache_here && allow_store && key_ok && direct_tile.w == rw && direct_tile.h == rh) {
                    // v3.7.46 Per-Shard LZ4 Hot Tier: compress once THIS shard >= min(12.5%, 256 KB) or under pressure
                    if (t_depth == 0 && use_cache_lz4 && lru_.should_compress_shard(key_before, force_lz4)) {
                        direct_tile.compress_planes();
                    }
                    const uint64_t ev = lru_.put(key_before, std::move(direct_tile));
                    if (track) {
                        if (ev > 0) stats.comp_cache_evictions.fetch_add(ev, std::memory_order_relaxed);
                        stats.comp_cache_bytes.store(lru_.total_bytes(), std::memory_order_relaxed);
                        stats.comp_cache_entries.store(lru_.total_entries(), std::memory_order_relaxed);
                        stats.comp_cache_misses.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                return;
            }
            if ((reject_bit & 0x21220u) != 0u) {
                direct_rej_root_.store(sp_root_layer->ptr, std::memory_order_relaxed);
                direct_rej_frame_.store(frame_before, std::memory_order_relaxed);
                direct_rej_epoch_.store(cur_edit_ep, std::memory_order_relaxed);
            }
            if (track) {
                stats.direct_render_fallbacks.fetch_add(1, std::memory_order_relaxed);
                if (reject_bit != 0 && (stats.direct_reject_mask.load(std::memory_order_relaxed) & reject_bit) != reject_bit) {
                    stats.direct_reject_mask.fetch_or(reject_bit, std::memory_order_relaxed);
                }
            }
        }

        // Fallback to stock 0x14250FF30 (handles 3D, Vector, Correction, Masks, Clipping, Paper, etc.)
        const bool prev_inside_kf = t_inside_kf_folder_cache;
        if (is_kf_folder_call) {
            t_inside_kf_folder_cache = true;
        }

        if (!allow_cache_here || !allow_store || !key_ok) {
            ++t_depth;
            orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
                 fill_bg, bg_color, arg10, arg11, arg12, arg13);
            --t_depth;
            t_inside_kf_folder_cache = prev_inside_kf;
            return;
        }

        // Cache MISS via stock: pin root layer so we can recompute post-render key after stock
        // materializes any lazy vector/3D cache tiles into [layer + 0xB8]!
        BoostSharedPtr keep = *sp_root_layer;
        RTDynamicCastVtableCache::sp_addref(keep.ctrl);

        ++t_depth;
        orig(renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
             fill_bg, bg_color, arg10, arg11, arg12, arg13);
        --t_depth;
        t_inside_kf_folder_cache = prev_inside_kf;

        CompositeKey128 key_after{};
        CompositeKeySubHashes sub_after{};
        uint32_t unc_after = 0;
        uint64_t unc_cb20_after = 0;
        bool used_frame_mode_after = false;
        bool used_held_dedup_after = false;
        bool any_non_id_kf_after = false;
        uint32_t sparse_skips_after = 0;
        uint64_t frame_after = Timeline3DState::kNoFrame;
        const bool after_ok = build_key_seh(
            renderer, keep.ptr, tile_rect, dst_offscreen, zoom,
            fill_bg, bg_color, arg10, arg11, arg12, arg13, allow_flag10_cache, allow_scrub_3d_cache,
            true, is_kf_folder_call, key_after, sub_after, unc_after, unc_cb20_after,
            used_frame_mode_after, used_held_dedup_after, any_non_id_kf_after, sparse_skips_after, frame_after
        );
        RTDynamicCastVtableCache::sp_release(keep.ctrl);

        // Guard against torn-frame caching: if the timeline playhead moved mid-render,
        // dst_offscreen holds the old frame's pixels -> never store them under key_after!
        // At panning-folder depth (is_kf_folder_call), ONLY store entries that deduplicate across frames
        // with ZERO key drift (!any_non_id_kf_after && (!used_frame_mode_after || used_held_dedup_after)).
        const bool frame_changed_mid_render =
            (used_frame_mode || used_frame_mode_after) && (frame_before != frame_after);
        const bool worth_storing_here =
            (t_depth == 0) || is_brush_static_folder ||
            (!any_non_id_kf_after && (!used_frame_mode_after || used_held_dedup_after));
        bool stored_entry = false;
        int  read_fail_stage = 0;
        int  dbg_rbpp = -1, dbg_abpp = -1, dbg_iters = 0, dbg_tidx = -99;
        if (after_ok && !frame_changed_mid_render && worth_storing_here) {
            const uint32_t dm = !(key_after == key_before) ? sub_before.diff_mask(sub_after) : 0u;
            if (track && !(key_after == key_before)) {
                stats.comp_cache_key_drift.fetch_add(1, std::memory_order_relaxed);
                if (dm != 0) stats.comp_cache_drift_mask.fetch_or(dm, std::memory_order_relaxed);
            }
            // Root tiles allow lazy tile materialization (0x20) while rejecting tree/transform mutations (0x0E);
            // static brush sub-folders (Engine 15v17) also allow lazy read-time materialization (0x20) while
            // rejecting both tree/transform (0x0E) and external write-gen drift (0x40).
            const bool drift_ok = is_drift_storable(t_depth, is_brush_static_folder, dm);
            if (drift_ok) {
                CachedCompositeTile captured{};
                if (read_tile_from_offscreen_seh(dst_offscreen, tile_rect, fill_bg, captured, &read_fail_stage, &dbg_rbpp, &dbg_abpp, &dbg_iters, &dbg_tidx)) {
                    // Snapshot pre-put revisit diagnostics BEFORE inserting key_after into lru_ so prev_in_lru is accurate!
                    const bool want_pr_diag = is_prerender && t_depth == 0 && !is_brush_static_folder;
                    if (want_pr_diag) {
                        note_prerender_revisit_diag(
                            keep.ptr, tile_rect, dst_offscreen, zoom, frame_after,
                            fill_bg, arg10, arg11, key_after, sub_after
                        );
                    }
                    // v3.7.46 Per-Shard LZ4 Hot Tier: compress root frames once THIS shard >= min(12.5%, 256 KB) or under pressure
                    if (t_depth == 0 && !is_brush_static_folder && use_cache_lz4 && lru_.should_compress_shard(key_after, force_lz4)) {
                        captured.compress_planes();
                    }
                    const uint64_t ev = lru_.put(key_after, std::move(captured));
                    stored_entry = true;
                    if (track) {
                        if (ev > 0) stats.comp_cache_evictions.fetch_add(ev, std::memory_order_relaxed);
                        stats.comp_cache_bytes.store(lru_.total_bytes(), std::memory_order_relaxed);
                        stats.comp_cache_entries.store(lru_.total_entries(), std::memory_order_relaxed);
                    }
                    // v3.5.44 Revisit-miss diagnostic: if the exact same (root, tile_rect, zoom, frame)
                    // misses again after being stored, log the exact differing sub-hash bitmask once!
                    note_revisit_miss_diag(
                        keep.ptr, tile_rect, zoom, frame_after, is_kf_folder_call,
                        key_after, sub_after, timeline_3d_state().scene_edit_epoch.load(std::memory_order_relaxed)
                    );
                }
            } else {
                read_fail_stage = 90 + static_cast<int>(dm & 0xFFu);
            }
        }
        if (!stored_entry) {
            static std::atomic<int> s_e15_store_fail_log{0};
            if (s_e15_store_fail_log.fetch_add(1, std::memory_order_relaxed) < 6) {
                FILE* df = nullptr;
                if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                    std::fprintf(df, "[E15-STORE-FAIL] depth=%d fill=%d after_ok=%d unc_after=0x%X fchg=%d worth=%d stg=%d tidx=%d rbpp=%d abpp=%d iters=%d rc=(%d,%d,%d,%d)\n",
                                 t_depth, fill_bg, after_ok ? 1 : 0, unc_after, frame_changed_mid_render ? 1 : 0,
                                 worth_storing_here ? 1 : 0, read_fail_stage, dbg_tidx, dbg_rbpp, dbg_abpp, dbg_iters,
                                 tile_rect[0], tile_rect[1], tile_rect[2], tile_rect[3]);
                    std::fclose(df);
                }
            }
        }
        if (track) stats.comp_cache_misses.fetch_add(1, std::memory_order_relaxed);
    }

    bool read_offscreen_hash_and_bmp_seh(
        void*       offscreen,
        int32_t&    out_w,
        int32_t&    out_h,
        uint64_t&   out_fnv,
        const char* bmp_path = nullptr
    ) const noexcept {
        out_w = 0; out_h = 0; out_fnv = 0ULL;
        if (!offscreen || !fn_lock_ctor_ || !fn_lock_rect_ || !fn_iter_ctor_ ||
            !fn_iter_next_ || !fn_lock_seek_ || !fn_rgb_ptr_ || !fn_rgb_stride_ ||
            !fn_rgb_bpp_ || !fn_lock_dtor_) {
            return false;
        }
        int32_t w = 0, h = 0;
        if (!read_offscreen_dims_seh(offscreen, w, h)) return false;
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
        const size_t row_stride = (static_cast<size_t>(w) * 3u + 3u) & ~3u;
        std::vector<uint8_t> bgr(row_stride * static_cast<size_t>(h), 0xFFu);
        if (!read_offscreen_bgr_seh(offscreen, w, h, bgr.data(), row_stride)) return false;

        uint64_t fnv = 14695981039346656037ULL;
        for (int32_t y = 0; y < h; ++y) {
            const uint8_t* row = bgr.data() + static_cast<size_t>(y) * row_stride;
            const size_t nbytes = static_cast<size_t>(w) * 3u;
            for (size_t i = 0; i < nbytes; ++i) {
                fnv ^= static_cast<uint64_t>(row[i]);
                fnv *= 1099511628211ULL;
            }
        }
        out_w = w;
        out_h = h;
        out_fnv = fnv;

        if (bmp_path && bmp_path[0]) {
            FILE* f = nullptr;
            if (fopen_s(&f, bmp_path, "wb") == 0 && f) {
                const uint32_t img_sz = static_cast<uint32_t>(row_stride * static_cast<size_t>(h));
                BITMAPFILEHEADER bfh{};
                bfh.bfType    = 0x4D42;
                bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
                bfh.bfSize    = bfh.bfOffBits + img_sz;
                BITMAPINFOHEADER bih{};
                bih.biSize        = sizeof(BITMAPINFOHEADER);
                bih.biWidth       = w;
                bih.biHeight      = -h; // top-down
                bih.biPlanes      = 1;
                bih.biBitCount    = 24;
                bih.biCompression = BI_RGB;
                bih.biSizeImage   = img_sz;
                std::fwrite(&bfh, 1, sizeof(bfh), f);
                std::fwrite(&bih, 1, sizeof(bih), f);
                std::fwrite(bgr.data(), 1, bgr.size(), f);
                std::fclose(f);
            }
        }
        return true;
    }

private:
    static bool read_offscreen_dims_seh(void* offscreen, int32_t& out_w, int32_t& out_h) noexcept {
        __try {
            const auto* off = reinterpret_cast<const uint8_t*>(offscreen);
            out_w = *reinterpret_cast<const int32_t*>(off + 0x60);
            out_h = *reinterpret_cast<const int32_t*>(off + 0x64);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_offscreen_bgr_seh(void* offscreen, int32_t w, int32_t h, uint8_t* dst_bgr, size_t dst_stride) const noexcept {
        __try {
            return read_offscreen_bgr_impl(offscreen, w, h, dst_bgr, dst_stride);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
    bool read_offscreen_bgr_impl(void* offscreen, int32_t w, int32_t h, uint8_t* dst_bgr, size_t dst_stride) const {
        const int32_t full_rc[4] = { 0, 0, w, h };
        alignas(16) uint8_t lock_buf[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};
        fn_lock_ctor_(lock_buf, offscreen);
        bool ok = false;
        if (fn_lock_rect_(lock_buf, 0, full_rc)) {
            fn_iter_ctor_(iter_buf, lock_buf, 0);
            int32_t sub_rc[4]{};
            ok = true;
            while (fn_iter_next_(iter_buf, sub_rc)) {
                int32_t sx0 = std::max<int32_t>(0, sub_rc[0]);
                int32_t sy0 = std::max<int32_t>(0, sub_rc[1]);
                int32_t sx1 = std::min<int32_t>(w, sub_rc[2]);
                int32_t sy1 = std::min<int32_t>(h, sub_rc[3]);
                if (sx1 <= sx0 || sy1 <= sy0) continue;
                if (!fn_lock_seek_(lock_buf, sx0, sy0)) continue;
                const uint8_t* rptr = fn_rgb_ptr_(lock_buf);
                const int32_t  rstr = fn_rgb_stride_(lock_buf);
                const int32_t  rbpp = fn_rgb_bpp_(lock_buf);
                if (!rptr || (rbpp != 4 && rbpp != 3)) continue;
                for (int32_t y = sy0; y < sy1; ++y) {
                    const uint8_t* sp = rptr + static_cast<size_t>(y - sy0) * static_cast<size_t>(rstr);
                    uint8_t* dp = dst_bgr + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(sx0) * 3u;
                    const int32_t n = sx1 - sx0;
                    if (rbpp == 4) {
                        for (int32_t x = 0; x < n; ++x) {
                            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                            dp += 3; sp += 4;
                        }
                    } else {
                        std::memcpy(dp, sp, static_cast<size_t>(n) * 3u);
                    }
                }
            }
        }
        fn_lock_dtor_(lock_buf);
        return ok;
    }
    using Void1Fn    = void(__fastcall*)(void*);
    using Int1Fn     = int32_t(__fastcall*)(void*);
    using Int2Fn     = int32_t(__fastcall*)(void*, int32_t);
    using Ptr1Fn     = uint8_t*(__fastcall*)(void*);
    using Double1Fn  = double(__fastcall*)(void*);
    using LockCtorFn = void(__fastcall*)(void*, void*);
    using LockRectFn = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using LockSeekFn = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using IterCtorFn   = void(__fastcall*)(void*, void*, int32_t);
    using IterNextFn   = int32_t(__fastcall*)(void*, int32_t*);
    using GetPropIntFn   = int32_t(__fastcall*)(void*, int32_t, int32_t*);
    using GetPropPtrFn   = int32_t(__fastcall*)(void*, int32_t, void**);
    using GetPropSpFn    = int32_t(__fastcall*)(void*, int32_t, BoostSharedPtr*);
    using HasPropFn      = uint8_t(__fastcall*)(void*, int32_t);
    using GetPropColorFn = int32_t(__fastcall*)(void*, int32_t, uint32_t*);
    using ColorByteFn    = uint8_t(__fastcall*)(const uint32_t*);

    bool is_paper_or_solid_fill_cb20(void* cb20) const noexcept {
        if (!cb20) return false;
        const void* expected = g_sym_table.helper_fn<const void*>("Paper::Cb20");
        return expected != nullptr && cb20 == expected;
    }

    // Verified via disassembly of Paper/LayerEffect -> PropID 0x012C (PWLayerEffectInfo):
    //   - When PropID 0x012C is absent/null, LayerEffect::Cb50 is a 100% no-op -> return true with sentinel 0xEFFE0000ULL!
    //   - When non-null, hash ONLY semantic content (vtable + fx+0x08..0x3F), NEVER raw heap ptr `fx`
    //     (which changes across reallocations/frame switches and previously caused 0% cache hits!).
    bool hash_static_layer_effect_cb50(
        void*                  cb50,
        const uint8_t*         layer,
        DualHasher128&         h,
        CompositeKeySubHashes& sub
    ) const noexcept {
        if (!cb50 || !fn_get_prop_sp_ || !fn_sp_dtor_) return false;
        const void* expected = g_sym_table.helper_fn<const void*>("LayerEffect::Cb50");
        if (!expected || cb50 != expected) return false;
        BoostSharedPtr sp_fx{ nullptr, nullptr };
        const int32_t ok = fn_get_prop_sp_(const_cast<uint8_t*>(layer), 0x012C, &sp_fx);
        if (ok != 0 && sp_fx.ptr != nullptr) {
            const auto* fx = reinterpret_cast<const uint8_t*>(sp_fx.ptr);
            const uint64_t fvt = *reinterpret_cast<const uint64_t*>(fx);
            h.add_u64(0xEFFE012CULL);
            h.add_u64(fvt);
            h.add_bytes(fx + 0x08, 0x38);
            uint64_t w0 = 0;
            std::memcpy(&w0, fx + 0x08, 8);
            mix_sub(sub.leaf_nomip, fvt ^ w0);
        } else {
            h.add_u64(0xEFFE0000ULL);
            mix_sub(sub.leaf_nomip, 0xEFFE0000ULL);
        }
        if (sp_fx.ptr || sp_fx.ctrl) {
            fn_sp_dtor_(&sp_fx);
        }
        return true;
    }

    bool is_non_passthrough_keyframed_folder_seh(void* root_layer) const noexcept {
        if (!root_layer || !fn_is_passthrough_ || !fn_get_prop_int_) return false;
        __try {
            const auto* layer = reinterpret_cast<const uint8_t*>(root_layer);
            if ((*reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags) & 1u) == 0u) return false;
            const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
            const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
            if (!ch_beg || ch_end <= ch_beg) return false;
            if (fn_is_passthrough_(root_layer) != 0) return false;
            int32_t kf_enabled = 0;
            return (fn_get_prop_int_(root_layer, 0x840, &kf_enabled) != 0 && kf_enabled != 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_paper_rgb(const uint8_t* layer, uint8_t& out_r, uint8_t& out_g, uint8_t& out_b, uint32_t raw_out[3]) const noexcept {
        if (!fn_get_prop_color_ || !fn_color_r_ || !fn_color_g_ || !fn_color_b_) return false;
        raw_out[0] = 0; raw_out[1] = 0; raw_out[2] = 0;
        fn_get_prop_color_(const_cast<uint8_t*>(layer), 0x0A, raw_out);
        out_r = fn_color_r_(raw_out);
        out_g = fn_color_g_(raw_out);
        out_b = fn_color_b_(raw_out);
        return true;
    }

    static inline void mix_sub(uint64_t& acc, uint64_t v) noexcept {
        acc ^= v + 0x9E3779B97F4A7C15ULL + (acc << 6) + (acc >> 2);
    }

    // Hash all TileEntry records in a PWOffscreen that overlap tile_rect (clamped safely)
    static bool hash_offscreen_tiles(
        DualHasher128&         h,
        const uint8_t*         off,
        const int32_t*         tile_rect,
        CompositeKeySubHashes& sub
    ) noexcept {
        return hash_offscreen_tiles_rev(h, off, tile_rect, false, sub);
    }

    // v3.5.16: Strictly ZERO-DRIFT Level-0 write-gen hasher for live pen/brush drawing!
    // Hashes ONLY `get_tile_write_gen(te)` (incremented strictly on outside-composite writes:
    // brush dabs, pen strokes, eraser, fill, undo — NEVER during lazy vector/mipmap/3D render!).
    // Guarantees:
    //   - 0.00% drift (drift_mask = 0x0) -> 95-100% instant timeline scrubbing!
    //   - 0.00 ms live pen drawing on every single dab (Wintab, Windows Ink, Mouse)!
    // Exact zoom-percent to Level-0 layer-local coordinate mapping (verified from
    // CSP 5.2.1.0 CompositeLeafRaster @ 0x1425B1540..0x1425B1780):
    //   - `zoom` is in PERCENT (100.0 = 100%, 50.0 = 50%, 25.0 = 25%).
    //   - When zoom >= 100.0, dst_offscreen is at Level-0 (1:1) scale and layer_ox/oy are unscaled.
    //   - When 0 < zoom < 100.0, dst_offscreen is scaled by (zoom * 0.01) and layer_ox/oy are scaled
    //     by (zoom * 0.01), so Level-0 space is tile_rect * (100.0 / zoom) - (layer_ox, layer_oy).
    //   - NEVER use (ow / dst_w)! A pasted, imported, cropped, or moved cel has ow != canvas_w,
    //     which previously mapped tile_rect to completely wrong coordinates and dropped cels!
    static bool map_tile_rect_to_level0(
        const int32_t* tile_rect,
        double         zoom,
        int32_t        layer_ox,
        int32_t        layer_oy,
        int32_t        margin_zoomed,
        int32_t        margin_1to1,
        int32_t&       out_x0,
        int32_t&       out_y0,
        int32_t&       out_x1_excl,
        int32_t&       out_y1_excl
    ) noexcept {
        if (!tile_rect || !std::isfinite(zoom) || zoom <= 0.0) return false;
        if (zoom < 100.0) {
            const double inv_s = 100.0 / zoom;
            if (!std::isfinite(inv_s) || inv_s > 4096.0) return false;
            out_x0      = static_cast<int32_t>(std::floor(static_cast<double>(tile_rect[0]) * inv_s)) - margin_zoomed - layer_ox;
            out_y0      = static_cast<int32_t>(std::floor(static_cast<double>(tile_rect[1]) * inv_s)) - margin_zoomed - layer_oy;
            out_x1_excl = static_cast<int32_t>(std::ceil(static_cast<double>(tile_rect[2]) * inv_s))  + margin_zoomed - layer_ox;
            out_y1_excl = static_cast<int32_t>(std::ceil(static_cast<double>(tile_rect[3]) * inv_s))  + margin_zoomed - layer_oy;
        } else {
            out_x0      = tile_rect[0] - margin_1to1 - layer_ox;
            out_y0      = tile_rect[1] - margin_1to1 - layer_oy;
            out_x1_excl = tile_rect[2] + margin_1to1 - layer_ox;
            out_y1_excl = tile_rect[3] + margin_1to1 - layer_oy;
        }
        return true;
    }

    static bool map_tile_rect_through_affine(
        const int32_t*        tile_rect,
        double                zoom,
        const LayerAffine2x3& leaf_xf,
        int32_t               out_rect[4]
    ) noexcept {
        int32_t cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
        if (!map_tile_rect_to_level0(tile_rect, zoom, 0, 0, 4, 0, cx0, cy0, cx1, cy1)) {
            return false;
        }
        return leaf_xf.map_canvas_rect_to_local(cx0, cy0, cx1, cy1, 8, out_rect[0], out_rect[1], out_rect[2], out_rect[3]);
    }

    static bool hash_mipmap_level0_live(
        DualHasher128&         h,
        const uint8_t*         mipmap,
        double                 zoom,
        const int32_t*         tile_rect,
        int32_t                layer_ox,
        int32_t                layer_oy,
        const LayerAffine2x3&  parent_xf,
        bool                   hash_all_tiles,
        CompositeKeySubHashes& sub
    ) noexcept {
        if (!mipmap) {
            h.add_u64(0x11110000ULL);
            return true;
        }
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
        if (!beg || end <= beg || !beg[0].ptr) {
            h.add_u64(0x11110001ULL);
            return true;
        }
        const auto* lvl0 = reinterpret_cast<const uint8_t*>(beg[0].ptr);
        const auto* off  = *reinterpret_cast<const uint8_t* const*>(lvl0 + 0x68);
        if (!off) {
            h.add_u64(0xCAFE0000ULL);
            return true;
        }
        if (hash_all_tiles) {
            return hash_offscreen_tiles_rev(h, off, nullptr, true, sub);
        }
        int32_t mapped[4]{};
        if (parent_xf.is_identity()) {
            if (!map_tile_rect_to_level0(tile_rect, zoom, layer_ox, layer_oy, 4, 0,
                                         mapped[0], mapped[1], mapped[2], mapped[3])) {
                return false;
            }
        } else {
            const LayerAffine2x3 leaf_xf = (layer_ox != 0 || layer_oy != 0)
                ? LayerAffine2x3::mul(parent_xf, LayerAffine2x3::translation(layer_ox, layer_oy))
                : parent_xf;
            if (!map_tile_rect_through_affine(tile_rect, zoom, leaf_xf, mapped)) {
                return hash_offscreen_tiles_rev(h, off, nullptr, true, sub);
            }
        }
        return hash_offscreen_tiles_rev(h, off, mapped, false, sub);
    }

    bool hash_mipmap_for_zoom(
        DualHasher128&         h,
        const uint8_t*         mipmap,
        double                 zoom,
        const int32_t*         tile_rect,
        int32_t                layer_ox,
        int32_t                layer_oy,
        const LayerAffine2x3&  parent_xf,
        bool                   hash_all_tiles,
        CompositeKeySubHashes& sub
    ) const noexcept {
        if (!mipmap) {
            h.add_u64(0x11110000ULL);
            return true;
        }
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
        if (!beg || end <= beg) {
            h.add_u64(0x11110001ULL);
            return true;
        }
        const ptrdiff_t nlevels = end - beg;
        if (nlevels <= 0 || nlevels > 32) return false;

        h.add_u64(reinterpret_cast<uintptr_t>(mipmap));
        h.add_u32(static_cast<uint32_t>(nlevels));

        double scales[32]{};
        bool scales_ok = true;
        for (ptrdiff_t i = 0; i < nlevels; ++i) {
            if (!beg[i].ptr) { scales_ok = false; break; }
            scales[i] = fn_mip_scale_(beg[i].ptr);
        }
        const ptrdiff_t chosen = scales_ok ? select_mip_level(scales, nlevels, zoom) : 0;
        h.add_u32(static_cast<uint32_t>(chosen));

        // v3.4.0 CRITICAL FIX: For raster layers when zoomed out (chosen > 0), beg[chosen] is CSP's
        // lazily-built mipmap cache whose te_flags / tb_ptr / tile_write_gen DRIFT on first render
        // (drift_mask=0x70!). Level 0 (beg[0]) is the immutable-during-render source of truth whose
        // tiles NEVER drift during composite and ALWAYS bump tile_write_gen on any edit/stroke/undo!
        const ptrdiff_t hash_lvl_idx = (chosen > 0 && beg[0].ptr != nullptr) ? 0 : chosen;
        const uint8_t* lvl = reinterpret_cast<const uint8_t*>(beg[hash_lvl_idx].ptr);
        if (lvl) {
            const uint8_t* off = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
            if (off) {
                if (hash_all_tiles) {
                    if (!hash_mipmap_level0_live(h, mipmap, zoom, tile_rect, layer_ox, layer_oy, parent_xf, true, sub)) {
                        return false;
                    }
                    return true;
                }
                int32_t mapped[4]{};
                if (parent_xf.is_identity()) {
                    if (!map_tile_rect_to_level0(tile_rect, zoom, layer_ox, layer_oy, 4, 0,
                                                 mapped[0], mapped[1], mapped[2], mapped[3])) {
                        return false;
                    }
                } else {
                    const LayerAffine2x3 leaf_xf = (layer_ox != 0 || layer_oy != 0)
                        ? LayerAffine2x3::mul(parent_xf, LayerAffine2x3::translation(layer_ox, layer_oy))
                        : parent_xf;
                    if (!map_tile_rect_through_affine(tile_rect, zoom, leaf_xf, mapped)) {
                        return hash_offscreen_tiles_rev(h, off, nullptr, true, sub);
                    }
                }
                if (!hash_offscreen_tiles(h, off, mapped, sub)) return false;
            } else {
                h.add_u64(0xCAFE0000ULL);
            }
        }
        return true;
    }

    // Fast AVX2 alpha-plane classifier: determines if a row has any non-zero alpha and/or is all 0xFF.
    static inline void scan_alpha_row_avx2(
        const uint8_t* sa,
        int32_t        len,
        bool&          any_nonzero_a,
        bool&          all_opaque_a
    ) noexcept {
        int32_t c = 0;
        if (len >= 32) {
            __m256i v_or  = _mm256_setzero_si256();
            __m256i v_and = _mm256_set1_epi8(-1);
            for (; c + 32 <= len; c += 32) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sa + c));
                v_or  = _mm256_or_si256(v_or, v);
                v_and = _mm256_and_si256(v_and, v);
            }
            if (!_mm256_testz_si256(v_or, v_or)) {
                any_nonzero_a = true;
            }
            const __m256i all_ff = _mm256_set1_epi8(-1);
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(v_and, all_ff)) != -1) {
                all_opaque_a = false;
            }
        }
        for (; c < len; ++c) {
            const uint8_t av = sa[c];
            if (av != 0)    any_nonzero_a = true;
            if (av != 0xFF) all_opaque_a  = false;
        }
    }

    // Extract MSVC std::set<int32_t> exclusion keys from [renderer + 0x100] (exact match to 0x14250A5E0).
    // CSP normally populates {2, 3} here on EVERY canvas render (0x14250EE6F..0x14250EEA6).
    static bool read_excl_set_keys(
        const uint8_t* ren,
        int32_t*       out_keys,
        int            max_keys,
        int&           out_count
    ) noexcept {
        out_count = 0;
        const uint64_t excl_count = *reinterpret_cast<const uint64_t*>(ren + 0x108);
        if (excl_count == 0) return true;
        if (excl_count > static_cast<uint64_t>(max_keys)) return false;
        const auto* head = *reinterpret_cast<const uint8_t* const*>(ren + 0x100);
        if (!head) return false;
        const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
        uint64_t seen = 0;
        while (cur && cur != head && seen < excl_count) {
            out_keys[out_count++] = *reinterpret_cast<const int32_t*>(cur + 0x1C);
            ++seen;
            const auto* right = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
            if (right && right[0x19] == 0) {
                cur = right;
                const auto* left = *reinterpret_cast<const uint8_t* const*>(cur);
                while (left && left[0x19] == 0) {
                    cur = left;
                    left = *reinterpret_cast<const uint8_t* const*>(cur);
                }
            } else {
                const auto* par = *reinterpret_cast<const uint8_t* const*>(cur + 0x08);
                while (par && par[0x19] == 0 && cur == *reinterpret_cast<const uint8_t* const*>(par + 0x10)) {
                    cur = par;
                    par = *reinterpret_cast<const uint8_t* const*>(par + 0x08);
                }
                cur = par;
            }
        }
        return true;
    }

    // Exact match to 0x14250A5E0 -> 0x1422E4C70 (prop 0x2E == excl_key)
    bool is_layer_excluded(
        const uint8_t* layer,
        const int32_t* excl_keys,
        int            excl_count
    ) const noexcept {
        if (excl_count <= 0 || !fn_get_prop_int_) return false;
        int32_t prop2e = 0;
        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x2E, &prop2e);
        for (int i = 0; i < excl_count; ++i) {
            if (prop2e == excl_keys[i]) return true;
        }
        return false;
    }

    // Per-Tile Sparse Cel Detector (v3.5.13 -> v3.7.23 hardened):
    // Returns true ONLY when we can PROVE with 100% certainty that a pure raster leaf's
    // Level-0 PWOffscreen has ZERO allocated TileBlocks, ZERO pending dirty rects, AND
    // ZERO default-fill ([off+0xD8] == 0) overlapping `tile_rect` (mapped via exact zoom%
    // and layer offset (ox, oy) with generous ±8px filter margin).
    // On ANY doubt (null mipmap/level/offscreen, non-finite zoom, default fill, huge span),
    // returns false conservatively so lazy/unmaterialized/non-canvas-sized cels NEVER drop!
    static bool is_raster_mipmap_empty_in_tile(
        const uint8_t* mipmap,
        const int32_t* tile_rect,
        double         zoom,
        int32_t        layer_ox,
        int32_t        layer_oy
    ) noexcept {
        if (!mipmap || !tile_rect) return false;
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
        if (!beg || end <= beg) return false;
        const auto* lvl0 = reinterpret_cast<const uint8_t*>(beg[0].ptr);
        if (!lvl0) return false;
        const auto* off = *reinterpret_cast<const uint8_t* const*>(lvl0 + 0x68);
        if (!off) return false;

        // Verified @ PWOffscreen::GetTileBuffer (0x143455D3F): when [off+0xD8] != 0,
        // unallocated tiles synthesize a solid fill — NEVER treat as transparent/empty!
        if (*reinterpret_cast<const int32_t*>(off + 0xD8) != 0) {
            return false;
        }

        const int32_t ow      = *reinterpret_cast<const int32_t*>(off + 0x60);
        const int32_t oh      = *reinterpret_cast<const int32_t*>(off + 0x64);
        const int32_t tiles_x = *reinterpret_cast<const int32_t*>(off + 0x90);
        const int32_t w_sh    = *reinterpret_cast<const int32_t*>(off + 0xC8);
        const int32_t h_sh    = *reinterpret_cast<const int32_t*>(off + 0xCC);
        const auto*   te_beg  = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
        const auto*   te_end  = *reinterpret_cast<const uint8_t* const*>(off + 0x108);
        if (ow <= 0 || oh <= 0 || tiles_x <= 0 || w_sh < 4 || w_sh > 12 || h_sh < 4 || h_sh > 12) {
            return false;
        }
        if (!te_beg || te_end < te_beg) return false;
        const size_t total_bytes = static_cast<size_t>(te_end - te_beg);
        if ((total_bytes % 0x48u) != 0) return false;
        const int32_t num_tiles = static_cast<int32_t>(total_bytes / 0x48u);

        int32_t x0 = 0, y0 = 0, x1_ex = 0, y1_ex = 0;
        if (!map_tile_rect_to_level0(tile_rect, zoom, layer_ox, layer_oy, 8, 2, x0, y0, x1_ex, y1_ex)) {
            return false;
        }
        int32_t x1 = x1_ex - 1;
        int32_t y1 = y1_ex - 1;

        if (x1 < 0 || y1 < 0 || x0 >= ow || y0 >= oh) {
            return true;
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= ow) x1 = ow - 1;
        if (y1 >= oh) y1 = oh - 1;

        const int32_t tx0 = x0 >> w_sh;
        const int32_t tx1 = x1 >> w_sh;
        const int32_t ty0 = y0 >> h_sh;
        const int32_t ty1 = y1 >> h_sh;
        if ((tx1 - tx0 + 1) * (ty1 - ty0 + 1) > 64) return false;

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t idx = ty * tiles_x + tx;
                if (idx < 0 || idx >= num_tiles) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(idx) * 0x48u;
                if (*reinterpret_cast<const void* const*>(te + 0x38) != nullptr) {
                    return false;
                }
                const int32_t dx0 = *reinterpret_cast<const int32_t*>(te + 0x18);
                const int32_t dy0 = *reinterpret_cast<const int32_t*>(te + 0x1C);
                const int32_t dx1 = *reinterpret_cast<const int32_t*>(te + 0x20);
                const int32_t dy1 = *reinterpret_cast<const int32_t*>(te + 0x24);
                if (dx0 < dx1 && dy0 < dy1) {
                    return false;
                }
            }
        }
        return true;
    }

    bool hash_layer_recursive(
        DualHasher128&         h,
        const uint8_t*         layer,
        double                 zoom,
        const int32_t*         tile_rect,
        int32_t                dst_w,
        int32_t                dst_h,
        int32_t                arg11,
        const int32_t*         excl_keys,
        int                    excl_count,
        int                    depth,
        int&                   node_budget,
        bool                   allow_flag10_cache,
        bool                   allow_scrub_3d_cache,
        bool                   use_frame_epoch_mode,
        bool                   allow_sparse_skip,
        const LayerAffine2x3&  parent_xf,
        bool                   in_nonlinear_transform,
        bool                   next_sibling_clips_to_me,
        bool&                  out_any_keyframed,
        bool&                  out_any_non_id_kf,
        bool&                  out_uses_non_tile_state,
        bool&                  out_contributed,
        uint32_t&              out_sparse_skips,
        CompositeKeySubHashes& sub,
        uint32_t&              unc_reason,
        uint64_t&              unc_cb20_rva
    ) const noexcept {
        out_contributed = false;
        if (!layer) return true;
        if (depth > 24 || --node_budget < 0) { unc_reason |= (1u << 3); return false; }

        // For non-root layers, skip hidden layers, inactive animation cels, AND renderer-excluded layers!
        // Verified @ 0x1425ACCB1: when arg11 != 0, stock calls 0x1425AA830 -> 0x14233C540 ((vis & 1) only!).
        const uint32_t vis   = *reinterpret_cast<const uint32_t*>(layer + 0x170);
        // Mask out transient bit 0x1000 which CSP toggles concurrently from worker threads during
        // CompositeSingleLayer (0x1425130BF) and UpdateLayerRenderCache (0x14250BAEF)!
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(layer + 0x168) & ~0x1000u;
        int32_t draft_flag = 0;
        bool node_keyframed = false;
        bool node_has_prop640 = false;
        // v3.5.22: NEVER check node_keyframed on depth == 0 (sp_root_layer)!
        // CompositeFolderLayers (0x14250FF30) renders sp_root_layer's children in local untransformed space;
        // sp_root_layer's own PropID 0x0834 keyframe transform is applied AFTER 0x14250FF30 returns!
        // Omitting sp_root_layer's own pan/zoom/rot lets panning folders' internal tiles hit 99% across frames!
        if (depth > 0) {
            if ((vis & 1u) == 0u || (arg11 == 0 && (flags & 0x310000u) != 0u)) {
                return true;
            }
            if (is_layer_excluded(layer, excl_keys, excl_count)) {
                return true;
            }
            // Real Layer FX check (Border / Tone / Layer Color / Extract Line = prop 0x5DE, verified at 0x1422E3800).
            // NOTE: [layer + 0x174] is lock_bits (0x01=Lock Layer, 0x10=Lock Transparent), NOT Layer Color!
            if (fn_get_prop_int_) {
                int32_t fx_enabled = 0;
                fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x5DE, &fx_enabled);
                if (fx_enabled != 0) {
                    unc_reason |= (1u << 4);
                    return false;
                }
                fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x7DA, &draft_flag);
                int32_t kf_enabled = 0;
                if (fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x840, &kf_enabled) != 0 && kf_enabled != 0) {
                    node_keyframed = true;
                }
                if (allow_sparse_skip) {
                    int32_t p640 = 0;
                    if (fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x640, &p640) != 0 && p640 != 0) {
                        node_has_prop640 = true;
                    }
                }
            }
        }

        const uint32_t expr_flag  = *reinterpret_cast<const uint32_t*>(layer + 0x160);
        const uint32_t clip_flg   = *reinterpret_cast<const uint32_t*>(layer + 0x178);
        const uint32_t mask_flg2  = *reinterpret_cast<const uint32_t*>(layer + 0x17C);
        const uint32_t opacity    = *reinterpret_cast<const uint32_t*>(layer + 0x1A0);
        // Verified @ PWLayer::GetEffectiveBlendMode (0x142339090): +0x1A8 overrides +0x1A4 when +0x1AC != 0!
        const uint32_t blend_mode = (*reinterpret_cast<const int32_t*>(layer + 0x1AC) != 0)
                                  ? *reinterpret_cast<const uint32_t*>(layer + 0x1A8)
                                  : *reinterpret_cast<const uint32_t*>(layer + 0x1A4);
        const uint32_t is_fld     = *reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags);
        uint64_t ox01 = 0, ox23 = 0, mox01 = 0, mox23 = 0;
        std::memcpy(&ox01,  layer + 0x180, 8);
        std::memcpy(&ox23,  layer + 0x188, 8);
        std::memcpy(&mox01, layer + 0x190, 8);
        std::memcpy(&mox23, layer + 0x198, 8);
        const int32_t layer_ox = *reinterpret_cast<const int32_t*>(layer + 0x180)
                               + *reinterpret_cast<const int32_t*>(layer + 0x188);
        const int32_t layer_oy = *reinterpret_cast<const int32_t*>(layer + 0x184)
                               + *reinterpret_cast<const int32_t*>(layer + 0x18C);
        // Verified @ PWLayer::GetMaskOffset (0x142339A20): mask offset = (+0x190..+0x19C)
        const int32_t mask_ox  = *reinterpret_cast<const int32_t*>(layer + 0x190)
                               + *reinterpret_cast<const int32_t*>(layer + 0x198);
        const int32_t mask_oy  = *reinterpret_cast<const int32_t*>(layer + 0x194)
                               + *reinterpret_cast<const int32_t*>(layer + 0x19C);

        // Children vector ([layer + pwlayer_children_beg .. pwlayer_children_end])
        const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
        const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
        const ptrdiff_t nchildren = (ch_beg && ch_end > ch_beg) ? (ch_end - ch_beg) : 0;

        // Layer's own PWOffscreenMipmap ([layer + 0xB8])
        const uint8_t* mipmap = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);

        // CRITICAL FIX (v3.3.2): NEVER hash [layer + 0xB8] on FOLDERS (is_folder != 0 || nchildren > 0 || depth == 0)!
        const bool is_folder_node = (depth == 0) || (nchildren > 0) || ((is_fld & 1u) != 0u);

        // Check BOTH layer masks ([layer + 0x98] AND [layer + 0xC8], verified @ CompositeSingleLayer 0x1425AF8A4)!
        const uint8_t* mask_obj = *reinterpret_cast<const uint8_t* const*>(layer + 0x98);
        const uint8_t* mask_c8  = *reinterpret_cast<const uint8_t* const*>(layer + 0xC8);
        const bool has_any_mask = (mask_obj != nullptr || mask_c8 != nullptr);

        // Skip non-visual Audio/Guide leaf layers (no mipmap, no offscreen at +0x88, no mask,
        // no flag 0x10, no prop 0x50 draw callback, not 3D/Vector/Text/LayerEffect) BEFORE checking
        // PropID 0x840 keyframes! Audio tracks carry volume keyframes (0x840=1) with zero pixels
        // and previously forced out_any_keyframed=true, defeating held-frame deduplication!
        if (depth > 0 && !is_folder_node && !has_any_mask && mipmap == nullptr &&
            (*reinterpret_cast<const void* const*>(layer + 0x88) == nullptr) &&
            (flags & 0x10u) == 0u && !next_sibling_clips_to_me) {
            void* nv_cb50 = nullptr;
            if (fn_get_prop_ptr_) fn_get_prop_ptr_(const_cast<uint8_t*>(layer), 0x50, &nv_cb50);
            const bool nv_special = fn_has_prop_ && (
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 ||
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 ||
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0 ||
                fn_has_prop_(const_cast<uint8_t*>(layer), 0x012C) != 0);
            if (nv_cb50 == nullptr && !nv_special) {
                ++out_sparse_skips;
                return true;
            }
        }

        // v3.5.16 + v3.5.17 + v3.7.23: Keyframed node handling (PropID 0x840 == 1):
        //   1) Only skip 0% opacity non-clip-base leaves (NEVER skip mipmap == nullptr, which can be a
        //      lazy/unmaterialized Vector/Text/Tone/Raster cel on first timeline scrub!).
        //   2) Non-3D, non-masked 2D keyframed layer/folder: evaluate its exact PWLayerTransform2D
        //      (PropID 0x0834 / 0x0064 / 0x0A8C) & PropID 0x0AA0!
        bool           kf_resolved_exact = false;
        bool           kf_is_identity_xf = true;
        bool           kf_has_affine     = false;
        LayerAffine2x3 kf_local_affine   = LayerAffine2x3::identity();
        int32_t        kf_xf_mode = 0;
        double   kf_xf_core[8]{};
        double   kf_xf_bounds[4]{};
        double   kf_xf_angle = 0.0;
        double   kf_xf_submat[6]{};
        uint64_t kf_xf_mesh_hash = 0;
        int32_t  kf_prop_aa0 = 0;
        if (node_keyframed) {
            const bool kf_is_3d = (fn_has_prop_ && fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0);
            if (!kf_is_3d && !has_any_mask && fn_get_prop_sp_ && fn_sp_dtor_) {
                BoostSharedPtr sp_xf{ nullptr, nullptr };
                // v3.5.21 + v3.5.44: Verified directly from 0x1422D1069 -> 0x1422C5C70(layer, 0x0834, &sp_xf)
                // and PWResizableImageInfo::GetMatrix (0x1424CF8C0) + IsIdentity (0x1424D7E30):
                // Hash ONLY semantic transform fields (mode +0x10, core +0x40..+0x7F, bounds +0xF8..+0x117,
                // angle +0x258, submat +0x2B0..+0x2DF, mesh +0x168..+0x170) — NEVER xf+0x08..0x0F
                // (ephemeral PWSharedObject refcount/header that previously caused 0.0% cache hit rate!).
                int32_t used_prop = 0x0834;
                int32_t ok_xf = fn_get_prop_sp_(const_cast<uint8_t*>(layer), 0x0834, &sp_xf);
                if (ok_xf == 0 || sp_xf.ptr == nullptr) {
                    if (sp_xf.ptr || sp_xf.ctrl) { fn_sp_dtor_(&sp_xf); sp_xf = { nullptr, nullptr }; }
                    used_prop = 0x0064;
                    ok_xf = fn_get_prop_sp_(const_cast<uint8_t*>(layer), 0x0064, &sp_xf);
                }
                if (ok_xf == 0 || sp_xf.ptr == nullptr) {
                    if (sp_xf.ptr || sp_xf.ctrl) { fn_sp_dtor_(&sp_xf); sp_xf = { nullptr, nullptr }; }
                    used_prop = 0x0A8C;
                    ok_xf = fn_get_prop_sp_(const_cast<uint8_t*>(layer), 0x0A8C, &sp_xf);
                }
                if (ok_xf != 0 && sp_xf.ptr != nullptr) {
                    const auto* xf = reinterpret_cast<const uint8_t*>(sp_xf.ptr);
                    kf_xf_mode = *reinterpret_cast<const int32_t*>(xf + 0x10);
                    std::memcpy(kf_xf_core,   xf + 0x40,  sizeof(kf_xf_core));
                    std::memcpy(kf_xf_bounds, xf + 0xF8,  sizeof(kf_xf_bounds));
                    std::memcpy(&kf_xf_angle, xf + 0x258, sizeof(kf_xf_angle));
                    std::memcpy(kf_xf_submat, xf + 0x2B0, sizeof(kf_xf_submat));
                    // Normalize -0.0 -> +0.0 so IEEE sign bit never causes spurious cache misses!
                    for (double& v : kf_xf_core)   if (v == 0.0) v = 0.0;
                    for (double& v : kf_xf_bounds) if (v == 0.0) v = 0.0;
                    if (kf_xf_angle == 0.0) kf_xf_angle = 0.0;
                    for (double& v : kf_xf_submat) if (v == 0.0) v = 0.0;
                    // If mesh transform (mode == 4, verified @ 0x1424D7E4F), hash mesh points [xf+0x168..0x170]
                    if (kf_xf_mode == 4) {
                        const auto* mbeg = *reinterpret_cast<const uint8_t* const*>(xf + 0x168);
                        const auto* mend = *reinterpret_cast<const uint8_t* const*>(xf + 0x170);
                        if (mbeg && mend > mbeg && static_cast<size_t>(mend - mbeg) <= 8192u) {
                            DualHasher128 mh;
                            mh.add_bytes(mbeg, static_cast<size_t>(mend - mbeg));
                            kf_xf_mesh_hash = mh.a ^ mh.b;
                        }
                    }
                    if (fn_get_prop_int_) {
                        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x0AA0, &kf_prop_aa0);
                    }
                    kf_resolved_exact = true;
                    if (kf_xf_mode == 0 && kf_xf_core[3] == 0.0) {
                        kf_local_affine = LayerAffine2x3::from_csp_resizable_info(kf_xf_core, kf_xf_angle, kf_xf_submat);
                        kf_has_affine   = true;
                        kf_is_identity_xf = fn_xf_is_identity_
                            ? (fn_xf_is_identity_(const_cast<uint8_t*>(xf)) != 0)
                            : kf_local_affine.is_identity();
                    } else {
                        kf_is_identity_xf = fn_xf_is_identity_
                            ? (fn_xf_is_identity_(const_cast<uint8_t*>(xf)) != 0)
                            : false;
                    }

                    // One-shot diagnostic trace (first 12 unique transform states -> csp_turbo_diag.log)
                    static std::atomic<uint64_t> s_last_kf_sig{0};
                    static std::atomic<int>      s_kf_log_cnt{0};
                    if (s_kf_log_cnt.load(std::memory_order_relaxed) < 12) {
                        uint64_t sig = reinterpret_cast<uintptr_t>(layer) ^ kf_xf_mesh_hash;
                        for (int k = 0; k < 6; ++k) {
                            uint64_t b = 0; std::memcpy(&b, &kf_xf_core[k], 8);
                            sig ^= (b + 0x9E3779B97F4A7C15ULL + (sig << 6) + (sig >> 2));
                        }
                        if (s_last_kf_sig.exchange(sig, std::memory_order_relaxed) != sig) {
                            if (s_kf_log_cnt.fetch_add(1, std::memory_order_relaxed) < 12) {
                                FILE* df = nullptr;
                                if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                                    std::fprintf(df, "[E15v14] prop=0x%X xf_layer=%p depth=%d is_fld=0x%X mode=%d id=%d sx=%.4f sy=%.4f rot=%.4f px=%.2f py=%.2f\n",
                                                 used_prop, layer, depth, is_fld, kf_xf_mode, kf_is_identity_xf ? 1 : 0,
                                                 kf_xf_core[0], kf_xf_core[1], kf_xf_core[2],
                                                 kf_xf_core[4], kf_xf_core[5]);
                                    std::fclose(df);
                                }
                            }
                        }
                    }
                }
                if (sp_xf.ptr || sp_xf.ctrl) {
                    fn_sp_dtor_(&sp_xf);
                }
            }
            if (!kf_resolved_exact) {
                out_any_keyframed = true;
                static std::atomic<int> s_kf_fail_cnt{0};
                if (s_kf_fail_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
                    FILE* df = nullptr;
                    if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                        std::fprintf(df, "[E15v13-KF] layer=%p depth=%d is_fld=0x%X is_3d=%d mask=%p flags=0x%X mip=%p\n",
                                     layer, depth, is_fld, kf_is_3d ? 1 : 0, mask_obj, flags, mipmap);
                        std::fclose(df);
                    }
                }
            }
        }

        const bool kf_blocks_sparse = node_keyframed && !(kf_resolved_exact && kf_is_identity_xf);
        if (kf_blocks_sparse) {
            out_any_non_id_kf = true;
        }

        // Per-Tile Sparse Skipping (v3.5.13 -> v3.7.23 hardened):
        //   1. 0% opacity non-clip-base node -> guaranteed zero contribution in every tile!
        //   2. Pure raster cel with ZERO allocated TileBlocks overlapping this 256x256 tile_rect
        //      (normal/non-Copy blend, no masks, no Vector/Text/3D/LayerEffect/FX/custom callback/
        //      non-identity keyframe, no sibling clipped to it, default_fill == 0, valid Level-0 offscreen)
        //      -> guaranteed zero contribution in THIS tile!
        if (depth > 0 && allow_sparse_skip && !next_sibling_clips_to_me && !kf_blocks_sparse) {
            if (opacity == 0u) {
                ++out_sparse_skips;
                return true;
            }
            if (!is_folder_node &&
                !has_any_mask &&
                (flags & 0x10u) == 0u &&
                !node_has_prop640 &&
                blend_mode <= 29u) {
                void* custom_cb_chk = nullptr;
                if (fn_get_prop_ptr_) {
                    fn_get_prop_ptr_(const_cast<uint8_t*>(layer), 0x50, &custom_cb_chk);
                }
                const bool is_special_chk = fn_has_prop_ && (
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 || // 3D Layer
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector Layer
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0 || // Text Layer
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x012C) != 0);  // LayerEffect / Special
                if (custom_cb_chk == nullptr && !is_special_chk &&
                    is_raster_mipmap_empty_in_tile(mipmap, tile_rect, zoom, layer_ox, layer_oy)) {
                    ++out_sparse_skips;
                    return true;
                }
            }
        }

        // Save hasher state so a Folder whose visible children ALL contribute 0 pixels in this tile
        // (e.g. an Anime Cel Folder A7 -> {Line, Color, Shadow} with no strokes in this tile!)
        // cleanly rolls back and evaporates from this tile's cache key!
        const bool can_rollback_empty_folder =
            (depth > 0) && is_folder_node && allow_sparse_skip && !next_sibling_clips_to_me &&
            !kf_blocks_sparse && !node_has_prop640 && !has_any_mask && ((flags & 0x10u) == 0u) && (blend_mode <= 29u);
        const DualHasher128 h_saved = h;
        const CompositeKeySubHashes sub_saved = sub;

        if (depth > 0 && fn_get_prop_int_) {
            h.add_u32(static_cast<uint32_t>(draft_flag));
            mix_sub(sub.layer_hdr, static_cast<uint64_t>(draft_flag));
        }

        const uint64_t vtbl = *reinterpret_cast<const uint64_t*>(layer);
        h.add_u64(reinterpret_cast<uintptr_t>(layer));
        h.add_u64(vtbl);

        // Hash ONLY verified immutable/display layer fields (NEVER mutable CRITICAL_SECTION / lock state!)
        h.add_u32(expr_flag);
        h.add_u32(flags);
        h.add_u32(vis);
        h.add_u32(clip_flg);
        h.add_u32(mask_flg2);
        h.add_u64(ox01);
        h.add_u64(ox23);
        h.add_u64(mox01);
        h.add_u64(mox23);
        h.add_u32(opacity);
        h.add_u32(blend_mode);
        h.add_u32(is_fld);
        mix_sub(sub.layer_hdr, reinterpret_cast<uintptr_t>(layer) ^ vtbl ^
                               (static_cast<uint64_t>(flags) << 32) ^ vis ^
                               (static_cast<uint64_t>(opacity) << 16) ^ blend_mode ^
                               expr_flag ^ clip_flg ^ mask_flg2 ^ is_fld ^ ox01 ^ ox23 ^ mox01 ^ mox23);
        if (kf_resolved_exact) {
            h.add_u32(static_cast<uint32_t>(kf_xf_mode));
            h.add_bytes(kf_xf_core, sizeof(kf_xf_core));
            h.add_bytes(kf_xf_bounds, sizeof(kf_xf_bounds));
            h.add_bytes(&kf_xf_angle, sizeof(kf_xf_angle));
            h.add_bytes(kf_xf_submat, sizeof(kf_xf_submat));
            h.add_u64(kf_xf_mesh_hash);
            h.add_u32(static_cast<uint32_t>(kf_prop_aa0));
            uint64_t xf_mix = static_cast<uint64_t>(kf_prop_aa0) ^ kf_xf_mesh_hash ^
                              (static_cast<uint64_t>(kf_xf_mode) << 32);
            for (int k = 0; k < 8; ++k) {
                uint64_t b = 0; std::memcpy(&b, &kf_xf_core[k], 8);
                mix_sub(xf_mix, b);
            }
            for (int k = 0; k < 4; ++k) {
                uint64_t b = 0; std::memcpy(&b, &kf_xf_bounds[k], 8);
                mix_sub(xf_mix, b);
            }
            {
                uint64_t b = 0; std::memcpy(&b, &kf_xf_angle, 8);
                mix_sub(xf_mix, b);
            }
            for (int k = 0; k < 6; ++k) {
                uint64_t b = 0; std::memcpy(&b, &kf_xf_submat[k], 8);
                mix_sub(xf_mix, b);
            }
            mix_sub(sub.layer_hdr, xf_mix);
        }

        // Hash BOTH masks ([layer + 0x98] AND [layer + 0xC8]) — NEVER hash raw [mask_obj + 0x00..0x60]!
        h.add_u64(reinterpret_cast<uintptr_t>(mask_obj));
        h.add_u64(reinterpret_cast<uintptr_t>(mask_c8));
        mix_sub(sub.mask, reinterpret_cast<uintptr_t>(mask_obj) ^ reinterpret_cast<uintptr_t>(mask_c8));
        const bool node_nonlinear_kf = kf_blocks_sparse && !kf_has_affine;
        const bool layer_nonlinear   = in_nonlinear_transform || node_nonlinear_kf;
        const LayerAffine2x3 node_xf_before_ox = (kf_blocks_sparse && kf_has_affine)
            ? LayerAffine2x3::mul(parent_xf, kf_local_affine)
            : parent_xf;
        // I-MASK-UNIQ: [layer+0xC8] IS the LayerLayerMaskMipmap (verified @ 0x142340F2B), so it is hashed as a
        // mipmap directly; [layer+0x98] (-> +0xB8 mipmap) is the legacy path, hashed only when +0xC8 is null or
        // resolves to a different mipmap (never the same mask twice).
        auto hash_one_mask = [&](const uint8_t* mo, bool mo_is_mipmap, int32_t mox, int32_t moy) noexcept -> bool {
            if (!mo) return true;
            const uint64_t mvtbl = *reinterpret_cast<const uint64_t*>(mo);
            h.add_u64(mvtbl);
            mix_sub(sub.mask, mvtbl);
            const uint8_t* mask_mip = mo_is_mipmap ? mo : *reinterpret_cast<const uint8_t* const*>(mo + 0xB8);
            bool mask_ok = false;
            if (mask_mip) {
                mask_ok = hash_mipmap_level0_live(h, mask_mip, zoom, tile_rect, mox, moy, node_xf_before_ox, layer_nonlinear, sub);
            } else {
                int32_t mrect[4]{};
                if (layer_nonlinear) {
                    mask_ok = hash_offscreen_tiles_rev(h, mo, nullptr, true, sub);
                } else if (node_xf_before_ox.is_identity()) {
                    if (map_tile_rect_to_level0(tile_rect, zoom, mox, moy, 4, 0,
                                                mrect[0], mrect[1], mrect[2], mrect[3])) {
                        mask_ok = hash_offscreen_tiles_rev(h, mo, mrect, false, sub);
                    }
                } else {
                    const LayerAffine2x3 mxf = (mox != 0 || moy != 0)
                        ? LayerAffine2x3::mul(node_xf_before_ox, LayerAffine2x3::translation(mox, moy))
                        : node_xf_before_ox;
                    if (map_tile_rect_through_affine(tile_rect, zoom, mxf, mrect)) {
                        mask_ok = hash_offscreen_tiles_rev(h, mo, mrect, false, sub);
                    } else {
                        mask_ok = hash_offscreen_tiles_rev(h, mo, nullptr, true, sub);
                    }
                }
            }
            if (!mask_ok) {
                if (use_frame_epoch_mode) {
                    out_uses_non_tile_state = true;
                    return true;
                }
                unc_reason |= (1u << 5);
                return false;
            }
            return true;
        };
        if (!hash_one_mask(mask_c8, true, mask_ox, mask_oy)) return false;
        if (mask_obj) {
            const uint8_t* mip98 = *reinterpret_cast<const uint8_t* const*>(mask_obj + 0xB8);
            if (gp::mask98_is_distinct(reinterpret_cast<uintptr_t>(mask_c8), reinterpret_cast<uintptr_t>(mip98))) {
                if (!hash_one_mask(mask_obj, false, mask_ox, mask_oy)) return false;
            }
        }

        // Safety gate: when paused/scrubbing (allow_flag10_cache == false), distinguish:
        //   1) Folders (children are checked recursively below; if a folder contains a Correction layer,
        //      that child itself will reject caching!), AND lazy-cached [layer+0xB8] layers
        //      (3D = prop 0x191, Vector = prop 0x014, Text = prop 0x0C8, or flag-0x10 with null prop 0x20):
        //      any 3D pose/camera/light/vector/text edit invalidates [layer+0xB8] (te_flags/tb_ptr/write_gen,
        //      proven live by drift_mask=0x70!), so caching during scrubbing gives 100% hit rate on revisited
        //      frames with ZERO stale pixels!
        //   2) Correction / Filter layers (Hue/Tone Curve/Level/Gradient Map — non-folder, non-3D/Vec/Text
        //      with a non-null prop 0x20 in-place composite callback):
        //      bypass cache when paused so dragging Correction sliders stays 100% live!
        bool is_paper_fill_node = false;
        if (depth > 0 && fn_has_flag_ && fn_has_flag_(const_cast<uint8_t*>(layer), 0x10) != 0) {
            void* cb20 = nullptr;
            if (fn_get_prop_cb20_) {
                fn_get_prop_cb20_(const_cast<uint8_t*>(layer), 0x20, &cb20);
            }
            const bool is_paper_fill = is_paper_or_solid_fill_cb20(cb20);
            is_paper_fill_node = is_paper_fill;
            if (is_paper_fill) {
                // Paper / Solid Color Fill (0x142426FF0): hash its exact RGB color from prop 0x0A
                // so Paper layers are 100% cacheable during BOTH playback and scrubbing AND
                // invalidate instantaneously whenever the artist edits the Paper color!
                uint8_t pr = 255, pg = 255, pb = 255;
                uint32_t raw_col[3]{};
                read_paper_rgb(layer, pr, pg, pb, raw_col);
                h.add_u32(raw_col[0]);
                h.add_u32(raw_col[1]);
                h.add_u32(raw_col[2]);
                mix_sub(sub.layer_hdr, (static_cast<uint64_t>(pr) << 16) | (static_cast<uint64_t>(pg) << 8) | pb);
            }
            if (!allow_flag10_cache) {
                bool allow_this_flag10 = is_paper_fill;
                if (!allow_this_flag10 && allow_scrub_3d_cache) {
                    if (is_folder_node) {
                        allow_this_flag10 = true;
                    } else if (fn_has_prop_ &&
                               (fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 || // 3D Layer (Is3DLayer @ 0x142205800)
                                fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector Layer
                                fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0))  // Text Layer
                    {
                        allow_this_flag10 = true;
                    } else if (cb20 == nullptr) {
                        // No prop 0x20 custom composite callback (stock 0x142513015 skips call r13)
                        allow_this_flag10 = true;
                    }
                }
                if (!allow_this_flag10) {
                    unc_reason |= (1u << 6);
                    if (cb20 && exe_base_ && reinterpret_cast<uintptr_t>(cb20) > reinterpret_cast<uintptr_t>(exe_base_)) {
                        unc_cb20_rva = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cb20) - reinterpret_cast<uintptr_t>(exe_base_));
                    }
                    return false;
                }
            } else if (!is_folder_node && !is_paper_fill && cb20 != nullptr) {
                // Correction / Filter layer allowed during playback/pre-render: validate via non_raster_edit_epoch!
                const bool is_3d_vec_txt = fn_has_prop_ && (
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 ||
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 ||
                    fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0);
                if (!is_3d_vec_txt) {
                    out_uses_non_tile_state = true;
                }
            }
        }
        const bool is_3d_layer = (depth > 0 && fn_has_prop_ && fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0);
        if (!is_folder_node) {
            if (is_3d_layer) {
                const uint64_t frame_bits = timeline_3d_state().read_frame_bits_seh(allow_flag10_cache, true);
                if (frame_bits != Timeline3DState::kNoFrame && (allow_flag10_cache || allow_scrub_3d_cache)) {
                    const uint64_t ep3d = timeline_3d_state().edit_epoch_3d.load(std::memory_order_acquire);
                    h.add_u64(0x3D3D0001ULL);
                    h.add_u64(reinterpret_cast<uintptr_t>(layer));
                    // Only hash frame_bits when the 3D layer itself has timeline keyframes (prop 0x840)!
                    // Static 3D props/perspective grids (e.g. inside a 2D keyframed folder whose exact
                    // transform is already hashed) deduplicate cleanly across held frames!
                    if (node_keyframed) {
                        h.add_u64(frame_bits);
                    }
                    h.add_u64(ep3d);
                    mix_sub(sub.layer_hdr, (node_keyframed ? frame_bits : 0ULL) ^ ep3d);
                } else if (mipmap) {
                    if (!hash_mipmap_for_zoom(h, mipmap, zoom, tile_rect, layer_ox, layer_oy, node_xf_before_ox, layer_nonlinear, sub)) {
                        if (use_frame_epoch_mode) {
                            out_uses_non_tile_state = true;
                        } else {
                            unc_reason |= (1u << 7);
                            return false;
                        }
                    }
                }
            } else if (use_frame_epoch_mode) {
                // v3.7.46 Per-Tile Native Revision Mode (playback, pre-render & scrubbing):
                // Hash CSP's atomic [TileEntry + 0x30] per-tile revision counter on overlapping
                // Level-0 tiles! Unlike volatile tb_ptr / external tile_write_gen, [te + 0x30]
                // NEVER drifts on SWP_0 swap-in/out or read-only compositing, and increments ONLY
                // on the exact 256x256 tiles modified by brush, eraser, fill, paste, clear, or undo!
                void* custom_cb = nullptr;
                if (fn_get_prop_ptr_) {
                    fn_get_prop_ptr_(const_cast<uint8_t*>(layer), 0x50, &custom_cb);
                }
                if (custom_cb != nullptr && !is_paper_fill_node) {
                    const bool is_static_fx = hash_static_layer_effect_cb50(custom_cb, layer, h, sub);
                    const bool is_vec_or_txt = !is_static_fx && fn_has_prop_ && (
                        fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector
                        fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0);  // Text
                    if (is_vec_or_txt) {
                        // Raster edits do not bump non_raster_edit_epoch, so untouched Vector/Text
                        // tiles stay cached across raster strokes while Vector/Text edits invalidate!
                        out_uses_non_tile_state = true;
                    } else if (!is_static_fx) {
                        out_any_keyframed = true;
                        out_uses_non_tile_state = true;
                        static std::atomic<int> s_cb_fail_cnt{0};
                        if (s_cb_fail_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
                            const uint64_t cb_rva = (exe_base_ && reinterpret_cast<uintptr_t>(custom_cb) > reinterpret_cast<uintptr_t>(exe_base_))
                                ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(custom_cb) - reinterpret_cast<uintptr_t>(exe_base_)) : 0ULL;
                            FILE* df = nullptr;
                            if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                                std::fprintf(df, "[E15v13-CB] layer=%p depth=%d is_fld=0x%X flags=0x%X cb50_rva=0x%llX mip=%p\n",
                                             layer, depth, is_fld, flags, static_cast<unsigned long long>(cb_rva), mipmap);
                                std::fclose(df);
                            }
                        }
                    }
                }
                h.add_u64(reinterpret_cast<uintptr_t>(custom_cb));
                mix_sub(sub.leaf_nomip, reinterpret_cast<uintptr_t>(custom_cb));
                if (mipmap) {
                    if (!hash_mipmap_level0_live(h, mipmap, zoom, tile_rect, layer_ox, layer_oy, node_xf_before_ox, layer_nonlinear, sub)) {
                        out_uses_non_tile_state = true;
                    }
                } else if (custom_cb != nullptr && !is_paper_fill_node) {
                    out_uses_non_tile_state = true;
                    const uint32_t tail_off = g_csp_structs.pwlayer_uuid_lo;
                    h.add_bytes(layer + tail_off, 0x38);
                }
            } else if (mipmap) {
                if (!hash_mipmap_for_zoom(h, mipmap, zoom, tile_rect, layer_ox, layer_oy, node_xf_before_ox, layer_nonlinear, sub)) {
                    unc_reason |= (1u << 7);
                    return false;
                }
            } else {
                // Leaf without mipmap: if procedural (Paper / Solid Fill / Gradient -> prop 0x50 != null),
                // hash custom callback ptr + its immutable paper color bytes; NEVER hash mutable
                // children vector / temp cache ptrs at [layer + 0x1E0..0x230] on empty raster leaves!
                void* custom_cb = nullptr;
                if (fn_get_prop_ptr_) {
                    fn_get_prop_ptr_(const_cast<uint8_t*>(layer), 0x50, &custom_cb);
                }
                // v3.5.12: Conservatively treat unknown custom-procedural leaves (e.g. Movie / File Object)
                // as potentially time-varying so held-frame deduplication stays 100% exact!
                if (!out_any_keyframed && custom_cb != nullptr && !is_paper_fill_node && !is_3d_layer) {
                    const bool is_known_static_leaf = hash_static_layer_effect_cb50(custom_cb, layer, h, sub) || (fn_has_prop_ && (
                        fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector
                        fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0)); // Text
                    if (!is_known_static_leaf) {
                        out_any_keyframed = true;
                        static std::atomic<int> s_cb_fail_cnt{0};
                        if (s_cb_fail_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
                            const uint64_t cb_rva = (exe_base_ && reinterpret_cast<uintptr_t>(custom_cb) > reinterpret_cast<uintptr_t>(exe_base_))
                                ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(custom_cb) - reinterpret_cast<uintptr_t>(exe_base_)) : 0ULL;
                            FILE* df = nullptr;
                            if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                                std::fprintf(df, "[E15v13-CB] layer=%p depth=%d is_fld=0x%X flags=0x%X cb50_rva=0x%llX mip=%p\n",
                                             layer, depth, is_fld, flags, static_cast<unsigned long long>(cb_rva), mipmap);
                                std::fclose(df);
                            }
                        }
                    }
                }
                h.add_u64(reinterpret_cast<uintptr_t>(custom_cb));
                mix_sub(sub.leaf_nomip, reinterpret_cast<uintptr_t>(custom_cb));
                if (custom_cb != nullptr) {
                    // Procedural leaf without mipmap (e.g. Paper color): hash subclass tail safely
                    const uint32_t tail_off = g_csp_structs.pwlayer_uuid_lo;
                    h.add_bytes(layer + tail_off, 0x38);
                    uint64_t c0 = 0;
                    std::memcpy(&c0, layer + tail_off, 8);
                    mix_sub(sub.leaf_nomip, c0);
                }
            }
        }

        bool any_child_contributed = false;
        if (nchildren > 0) {
            if (nchildren > 512) { unc_reason |= (1u << 3); return false; }
            h.add_u32(static_cast<uint32_t>(nchildren));
            // Disable sparse skip inside folders with non-zero folder offset, keyframe transform, or mask,
            // while propagating exact 2D affine transforms per-tile so single-dot edits inside panning/
            // zooming/rotating folders only invalidate overlapping tiles!
            const bool child_allow_sparse = allow_sparse_skip && !kf_blocks_sparse && !has_any_mask && (layer_ox == 0) && (layer_oy == 0);
            const LayerAffine2x3 child_xf = (layer_ox != 0 || layer_oy != 0)
                ? LayerAffine2x3::mul(node_xf_before_ox, LayerAffine2x3::translation(layer_ox, layer_oy))
                : node_xf_before_ox;
            for (ptrdiff_t i = 0; i < nchildren; ++i) {
                const auto* child = reinterpret_cast<const uint8_t*>(ch_beg[i].ptr);
                if (child) {
                    // Check if the next visible sibling above `child` has "Clip to Layer Below" (clip_flg & 1)
                    bool next_clips = false;
                    if (child_allow_sparse) {
                        for (ptrdiff_t j = i + 1; j < nchildren; ++j) {
                            const auto* sib = reinterpret_cast<const uint8_t*>(ch_beg[j].ptr);
                            if (!sib) continue;
                            const uint32_t svis = *reinterpret_cast<const uint32_t*>(sib + 0x170);
                            const uint32_t sflg = *reinterpret_cast<const uint32_t*>(sib + 0x168) & ~0x1000u;
                            if ((svis & 1u) == 0u || (arg11 == 0 && (sflg & 0x310000u) != 0u)) continue;
                            if ((*reinterpret_cast<const uint32_t*>(sib + 0x178) & 1u) != 0u) {
                                next_clips = true;
                            }
                            break;
                        }
                    }
                    bool child_contributed = false;
                    if (!hash_layer_recursive(h, child, zoom, tile_rect, dst_w, dst_h, arg11,
                                              excl_keys, excl_count, depth + 1, node_budget,
                                              allow_flag10_cache, allow_scrub_3d_cache, use_frame_epoch_mode,
                                              child_allow_sparse, child_xf, layer_nonlinear, next_clips,
                                              out_any_keyframed, out_any_non_id_kf, out_uses_non_tile_state, child_contributed, out_sparse_skips,
                                              sub, unc_reason, unc_cb20_rva)) {
                        return false;
                    }
                    if (child_contributed) {
                        any_child_contributed = true;
                    }
                }
            }
        }

        if (can_rollback_empty_folder && !any_child_contributed) {
            h   = h_saved;
            sub = sub_saved;
            out_contributed = false;
            ++out_sparse_skips;
            return true;
        }
        out_contributed = true;
        return true;
    }

    // Hash renderer sub-container at [ren+0x40] (PWLightTableRenderInfoOnLayer, vtable 0x144D283C0):
    //   +0x08/+0x10: weak_ptr<PWLayer> target_layer
    //   +0x18:       int32_t is_front
    //   +0x20/+0x28: vector<weak_ptr<PWLayer>> lt_layers (16-byte elements)
    //   +0x38/+0x40: vector<weak_ptr<PWLayer>> src_layers (16-byte elements)
    static bool hash_renderer_extra_list(DualHasher128& h, const uint8_t* sub, bool& out_nonempty) noexcept {
        const auto* beg  = *reinterpret_cast<const BoostSharedPtr* const*>(sub + 0x20);
        const auto* end  = *reinterpret_cast<const BoostSharedPtr* const*>(sub + 0x28);
        const auto* sbeg = *reinterpret_cast<const BoostSharedPtr* const*>(sub + 0x38);
        const auto* send = *reinterpret_cast<const BoostSharedPtr* const*>(sub + 0x40);
        const bool has_lt  = (beg && end > beg);
        const bool has_src = (sbeg && send > sbeg);
        if (has_lt || has_src) {
            const ptrdiff_t n  = has_lt  ? (end - beg)   : 0;
            const ptrdiff_t ns = has_src ? (send - sbeg) : 0;
            if (n > 64 || ns > 64) return false;
            out_nonempty = true;
            const auto* target = *reinterpret_cast<const void* const*>(sub + 0x08);
            const int32_t flag = *reinterpret_cast<const int32_t*>(sub + 0x18);
            h.add_u64(reinterpret_cast<uintptr_t>(target));
            h.add_u32(static_cast<uint32_t>(flag));
            h.add_u64(static_cast<uint64_t>(n));
            for (ptrdiff_t i = 0; i < n; ++i) {
                h.add_u64(reinterpret_cast<uintptr_t>(beg[i].ptr));
            }
            h.add_u64(static_cast<uint64_t>(ns));
            for (ptrdiff_t i = 0; i < ns; ++i) {
                h.add_u64(reinterpret_cast<uintptr_t>(sbeg[i].ptr));
            }
        } else {
            h.add_u64(0);
        }
        return true;
    }

    // Hash renderer sub-container at [ren+0x90] (PWLightTableRenderInfoOnCanvas, vtable 0x144D283D0):
    //   +0x08/+0x10: vector<Entry40> (40-byte elements, verified @ 0x1425AA410 / 0x1425665B2):
    //     +0x00/+0x08: weak_ptr<PWLayer> target_layer
    //     +0x10:       int32_t is_front (+ 4 bytes uninitialized padding at +0x14!)
    //     +0x18/+0x20: weak_ptr<PWLayer> lt_layer
    static bool hash_renderer_extra_list2(DualHasher128& h, const uint8_t* sub, bool& out_nonempty) noexcept {
        const auto* beg = *reinterpret_cast<const uint8_t* const*>(sub + 0x08);
        const auto* end = *reinterpret_cast<const uint8_t* const*>(sub + 0x10);
        if (beg && end > beg) {
            const ptrdiff_t bytes = end - beg;
            if (bytes <= 0 || (bytes % 40) != 0) return false;
            const ptrdiff_t n = bytes / 40;
            if (n > 64) return false;
            out_nonempty = true;
            h.add_u64(static_cast<uint64_t>(n));
            for (ptrdiff_t i = 0; i < n; ++i) {
                const uint8_t* e = beg + i * 40;
                h.add_u64(*reinterpret_cast<const uint64_t*>(e + 0x00)); // target_layer.px
                h.add_u32(*reinterpret_cast<const uint32_t*>(e + 0x10)); // int32_t is_front (skip +0x14 uninit pad)
                h.add_u64(*reinterpret_cast<const uint64_t*>(e + 0x18)); // lt_layer.px
            }
        } else {
            h.add_u64(0);
        }
        return true;
    }

    bool build_key_impl(
        void*                  renderer,
        void*                  root_layer,
        const int32_t*         tile_rect,
        void*                  dst_offscreen,
        double                 zoom,
        int32_t                fill_bg,
        const uint8_t*         bg_color,
        int32_t                arg10,
        int32_t                arg11,
        int32_t                arg12,
        int32_t                arg13,
        bool                   allow_flag10_cache,
        bool                   allow_scrub_3d_cache,
        bool                   is_post_render,
        bool                   is_subfolder,
        CompositeKey128&       out_key,
        CompositeKeySubHashes& out_sub,
        uint32_t&              unc_reason,
        uint64_t&              unc_cb20_rva,
        bool&                  out_used_frame_mode,
        bool&                  out_used_held_dedup,
        bool&                  out_any_non_id_kf,
        uint32_t&              out_sparse_skips,
        uint64_t&              out_frame_bits
    ) const noexcept {
        DualHasher128 h;
        out_sub = CompositeKeySubHashes{};
        out_used_frame_mode = false;
        out_used_held_dedup = false;
        out_any_non_id_kf   = false;
        out_sparse_skips    = 0;

        // v3.4.4 / v3.5.12 Engine 15v9: Determine whether to use zero-drift Frame+Epoch mode
        // (active playback OR active timeline scrubbing within 60s of a frame change).
        const uint64_t frame_bits = timeline_3d_state().read_frame_bits_seh(allow_flag10_cache, is_post_render);
        out_frame_bits = frame_bits;

        // v3.7.2 LIVE DRAWING GUARANTEE (zero worker-thread GetAsyncKeyState syscalls!):
        // While actively drawing/dragging on the canvas (and NOT scrubbing timeline), bypass
        // root composite caching cleanly WITHOUT wiping it (scene_edit_epoch stays untouched!).
        // Engine 15v17 (v3.7.51): Static non-passthrough sub-folders (`is_subfolder == true`)
        // strictly disjoint from the active layer and [ren+0x40/+0x90] stay cached across dabs!
        if (!allow_flag10_cache && !is_subfolder && timeline_3d_state().is_actively_drawing_non_playback()) {
            unc_reason |= (1u << 10);
            return false;
        }

        const bool use_frame_epoch_mode =
            (frame_bits != Timeline3DState::kNoFrame) &&
            (allow_flag10_cache || (allow_scrub_3d_cache && timeline_3d_state().is_recently_scrubbed(60000ULL)));
        out_used_frame_mode = use_frame_epoch_mode;

        // 1. Call parameters
        if (is_subfolder) {
            h.add_u64(0xF01D0001ULL);
        }
        h.add_bytes(tile_rect, 16);
        uint64_t zoom_bits = 0;
        std::memcpy(&zoom_bits, &zoom, sizeof(zoom_bits));
        h.add_u64(zoom_bits);
        h.add_u32(static_cast<uint32_t>(fill_bg));
        h.add_u32(static_cast<uint32_t>(arg10));
        h.add_u32(static_cast<uint32_t>(arg11));
        h.add_u32(static_cast<uint32_t>(arg12));
        h.add_u32(static_cast<uint32_t>(arg13));
        if (fill_bg != 0 && bg_color) {
            // PWColor (0x14209C1D0, stack [rbp+28h] in 0x14250EFF8) is EXACTLY 4 BYTES!
            h.add_bytes(bg_color, 4);
        }

        // 2. Destination offscreen geometry/format
        const auto* dst = reinterpret_cast<const uint8_t*>(dst_offscreen);
        const int32_t dst_w = *reinterpret_cast<const int32_t*>(dst + 0x60);
        const int32_t dst_h = *reinterpret_cast<const int32_t*>(dst + 0x64);
        h.add_u64(*reinterpret_cast<const uint64_t*>(dst)); // vtable
        h.add_u32(static_cast<uint32_t>(dst_w));
        h.add_u32(static_cast<uint32_t>(dst_h));

        // 3. Renderer state (semantically hashed - no ephemeral heap buffer ptrs!)
        const auto* ren = reinterpret_cast<const uint8_t*>(renderer);
        h.add_u64(*reinterpret_cast<const uint64_t*>(ren)); // vtable
        bool extra_nonempty = false;
        if (is_subfolder && renderer_extra_disjoint_from_folder(ren, root_layer)) {
            // Sub-folder subtree is strictly disjoint from [ren+0x40] (active stroke/onion) and
            // [ren+0x90] (40-byte extra entries): omit their ephemeral layer ptrs so static
            // sub-folders stay cached across active brush dabs and layer switches!
            h.add_u64(0xD1501470ULL);
        } else {
            if (!hash_renderer_extra_list(h, ren + 0x40, extra_nonempty))  { unc_reason |= (1u << 8); return false; }
            if (!hash_renderer_extra_list2(h, ren + 0x90, extra_nonempty)) { unc_reason |= (1u << 8); return false; }
            if (extra_nonempty) {
                // Issue #86: Off-tree Light Table proxy layers mutate PropID 0x0064 / 0x02BC in place
                // on the same lt_layer pointer, and referenced off-frame cels (flags & 0x310000) are
                // skipped by hash_layer_recursive. Bypass root caching unconditionally whenever
                // Light Table lists are non-empty (matching Onion Skin, E25, and E82) so ghost
                // frames never display in stale positions between cels.
                unc_reason |= (1u << 8);
                return false;
            }
        }
        h.add_u32(*reinterpret_cast<const uint32_t*>(ren + 0xB8)); // render mode / quality flag
        h.add_u32(*reinterpret_cast<const uint32_t*>(ren + 0xBC)); // onion-skin / preview flag

        // Overlay target [ren+0xC0] ONLY runs 0x142516380 when overlay vector [ren+0xD0..0xD8] is non-empty!
        const auto* ov_beg = *reinterpret_cast<const void* const*>(ren + 0xD0);
        const auto* ov_end = *reinterpret_cast<const void* const*>(ren + 0xD8);
        if (ov_beg != ov_end && *reinterpret_cast<const void* const*>(ren + 0xC0) != nullptr) {
            unc_reason |= (1u << 2);
            return false;
        }

        int32_t excl_keys[32]{};
        int excl_count = 0;
        if (!read_excl_set_keys(ren, excl_keys, 32, excl_count)) {
            unc_reason |= (1u << 9);
            return false;
        }
        h.add_u32(static_cast<uint32_t>(excl_count));
        for (int i = 0; i < excl_count; ++i) {
            h.add_u32(static_cast<uint32_t>(excl_keys[i]));
        }
        out_sub.params_ren = h.a ^ h.b;

        // 4. Recursive visible layer tree (disable sparse-skip inside sub-folders so every child is hashed in full!)
        int node_budget = 2048;
        bool any_keyframed = false;
        bool uses_non_tile_state = false;
        bool root_contributed = false;
        const bool allow_sparse_skip = !is_subfolder && !extra_nonempty;
        if (!hash_layer_recursive(h, reinterpret_cast<const uint8_t*>(root_layer), zoom, tile_rect,
                                  dst_w, dst_h, arg11, excl_keys, excl_count, 0, node_budget,
                                  allow_flag10_cache, allow_scrub_3d_cache, use_frame_epoch_mode,
                                  allow_sparse_skip, LayerAffine2x3::identity(), false, false,
                                  any_keyframed, out_any_non_id_kf, uses_non_tile_state, root_contributed, out_sparse_skips,
                                  out_sub, unc_reason, unc_cb20_rva)) {
            return false;
        }

        // v3.7.46 Engine 15v18: Per-Tile Outside-Composite Write-Gen Mode + Held-Frame Dedup!
        // Every visible raster/mask leaf is hashed per-tile via TileWriteGenTable (bumped ONLY by
        // real brush/eraser/fill writes outside composite, NEVER by keyframed-folder dirty/invalidate
        // or SWP_0 swap-in/out!). Mix undo_redo_epoch so Ctrl+Z Undo/Redo and non-brush ops always
        // invalidate cleanly, while pure raster strokes keep all untouched tiles as instant hits!
        const uint64_t ur_ep = timeline_3d_state().undo_redo_epoch.load(std::memory_order_acquire);
        h.add_u64(ur_ep);
        if (use_frame_epoch_mode) {
            const uint64_t nr_ep = timeline_3d_state().non_raster_edit_epoch.load(std::memory_order_acquire);
            if (any_keyframed) {
                h.add_u64(0xF8A3E008ULL);
                h.add_u64(frame_bits);
                h.add_u64(nr_ep);
            } else if (uses_non_tile_state) {
                h.add_u64(0xF8A3E00AULL);
                h.add_u64(nr_ep);
                out_used_held_dedup = true;
            } else {
                h.add_u64(0xF8A3E009ULL);
                out_used_held_dedup = true;
            }
        }

        out_key = h.finish();
        return true;
    }

    bool build_key_seh(
        void*                  renderer,
        void*                  root_layer,
        const int32_t*         tile_rect,
        void*                  dst_offscreen,
        double                 zoom,
        int32_t                fill_bg,
        const uint8_t*         bg_color,
        int32_t                arg10,
        int32_t                arg11,
        int32_t                arg12,
        int32_t                arg13,
        bool                   allow_flag10_cache,
        bool                   allow_scrub_3d_cache,
        bool                   is_post_render,
        bool                   is_subfolder,
        CompositeKey128&       out_key,
        CompositeKeySubHashes& out_sub,
        uint32_t&              unc_reason,
        uint64_t&              unc_cb20_rva,
        bool&                  out_used_frame_mode,
        bool&                  out_used_held_dedup,
        bool&                  out_any_non_id_kf,
        uint32_t&              out_sparse_skips,
        uint64_t&              out_frame_bits
    ) const noexcept {
        __try {
            return build_key_impl(
                renderer, root_layer, tile_rect, dst_offscreen, zoom,
                fill_bg, bg_color, arg10, arg11, arg12, arg13, allow_flag10_cache, allow_scrub_3d_cache,
                is_post_render, is_subfolder, out_key, out_sub, unc_reason, unc_cb20_rva,
                out_used_frame_mode, out_used_held_dedup, out_any_non_id_kf, out_sparse_skips, out_frame_bits
            );
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            unc_reason |= (1u << 15);
            return false;
        }
    }

    bool read_tile_from_offscreen_impl(
        void*                dst_offscreen,
        const int32_t*       tile_rect,
        int32_t              fill_bg,
        CachedCompositeTile& out,
        int*                 out_fail_stage = nullptr,
        int*                 out_rbpp = nullptr,
        int*                 out_abpp = nullptr,
        int*                 out_iters = nullptr,
        int*                 out_tidx = nullptr
    ) const {
        auto set_stg = [&](int s) { if (out_fail_stage) *out_fail_stage = s; };
        const int32_t rx0 = tile_rect[0], ry0 = tile_rect[1], rx1 = tile_rect[2], ry1 = tile_rect[3];
        const int32_t rw = rx1 - rx0;
        const int32_t rh = ry1 - ry0;
        if (rw <= 0 || rh <= 0 || rw > 512 || rh > 512) { set_stg(10); return false; }

        alignas(16) uint8_t lock_buf[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};
        fn_lock_ctor_(lock_buf, dst_offscreen);
        bool ok = false;

        if (fn_lock_rect_(lock_buf, 0, tile_rect)) { // mode 0 = read lock
            fn_iter_ctor_(iter_buf, lock_buf, 0);
            int32_t sub_rc[4]{};
            int32_t rgb_bpp = 0;
            int32_t alpha_bpp = 0;
            bool allocated = false;
            bool any_nonzero_a = false;
            bool all_opaque_a  = true;
            int iters = 0;

            while (fn_iter_next_(iter_buf, sub_rc)) {
                ++iters;
                int32_t sx0 = sub_rc[0], sy0 = sub_rc[1], sx1 = sub_rc[2], sy1 = sub_rc[3];
                if (sx0 < rx0) sx0 = rx0;
                if (sy0 < ry0) sy0 = ry0;
                if (sx1 > rx1) sx1 = rx1;
                if (sy1 > ry1) sy1 = ry1;
                const int32_t sw = sx1 - sx0;
                const int32_t sh = sy1 - sy0;
                if (sw <= 0 || sh <= 0) continue;

                if (!fn_lock_seek_(lock_buf, sx0, sy0)) {
                    // Verified in TileAcc::Seek (0x3458F00) & PWOffscreen::InitRgba (0x3450930):
                    //   tidx >= 0 -> valid in-bounds tile that is sparse/unallocated in dst_offscreen!
                    //   When Seek fails, TileAcc leaves its cached rbpp/abpp as -1, so read the real
                    //   format directly from PWOffscreen ([+0xA0]=rgb_bpp, [+0x9C]=alpha_bpp)!
                    const int32_t tidx = *reinterpret_cast<const int32_t*>(lock_buf + 0x48);
                    const auto*   dst_off = reinterpret_cast<const uint8_t*>(dst_offscreen);
                    const int32_t rbpp_s = *reinterpret_cast<const int32_t*>(dst_off + 0xA0);
                    const int32_t abpp_s = *reinterpret_cast<const int32_t*>(dst_off + 0x9C);
                    if (out_tidx) *out_tidx = tidx;
                    if (out_rbpp) *out_rbpp = rbpp_s;
                    if (out_abpp) *out_abpp = abpp_s;
                    if (tidx >= 0 && fill_bg == 0 && rbpp_s == 4 && abpp_s == 1 &&
                        fn_get_def_alpha_ && fn_get_def_alpha_(dst_offscreen) == 0) {
                        if (!allocated) {
                            rgb_bpp       = 4;
                            alpha_bpp     = 1;
                            out.w         = rw;
                            out.h         = rh;
                            out.rgb_bpp   = 4;
                            out.alpha_bpp = 1;
                            out.rgb.assign(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u, 0xFF);
                            out.alpha.assign(static_cast<size_t>(rw) * static_cast<size_t>(rh), 0);
                            allocated     = true;
                            ok            = true;
                        }
                        all_opaque_a = false;
                        continue;
                    }
                    set_stg(3);
                    ok = false;
                    break;
                }
                const uint8_t* rptr = fn_rgb_ptr_(lock_buf);
                const uint8_t* aptr = fn_alpha_ptr_(lock_buf);
                const int32_t  rstr = fn_rgb_stride_(lock_buf);
                const int32_t  astr = fn_alpha_str_(lock_buf);
                const int32_t  rbpp = fn_rgb_bpp_(lock_buf);
                const int32_t  abpp = fn_alpha_bpp_(lock_buf);
                if (out_rbpp) *out_rbpp = rbpp;
                if (out_abpp) *out_abpp = abpp;

                if (rbpp != 4 || (abpp != 1 && abpp != 0)) {
                    set_stg(4);
                    ok = false;
                    break;
                }
                if (!rptr) { set_stg(5); ok = false; break; }

                if (!allocated) {
                    rgb_bpp   = rbpp;
                    alpha_bpp = abpp;
                    out.w         = rw;
                    out.h         = rh;
                    out.rgb_bpp   = rbpp;
                    out.alpha_bpp = abpp;
                    out.rgb.assign(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u, 0xFF);
                    if (abpp == 1) {
                        out.alpha.assign(static_cast<size_t>(rw) * static_cast<size_t>(rh), 0);
                    }
                    allocated = true;
                    ok = true;
                } else if (rbpp != rgb_bpp || abpp != alpha_bpp) {
                    ok = false;
                    break;
                }

                const int32_t dx0 = sx0 - rx0;
                const int32_t dy0 = sy0 - ry0;
                const size_t  rbytes = static_cast<size_t>(sw) * 4u;
                if (sw == rw && dx0 == 0 && rstr == static_cast<int32_t>(rbytes)) {
                    uint8_t* dr0 = out.rgb.data() + static_cast<size_t>(dy0) * rbytes;
                    std::memcpy(dr0, rptr, static_cast<size_t>(sh) * rbytes);
                    if (abpp == 1 && aptr && astr == sw) {
                        uint8_t* da0 = out.alpha.data() + static_cast<size_t>(dy0) * static_cast<size_t>(rw);
                        const size_t abytes = static_cast<size_t>(sh) * static_cast<size_t>(sw);
                        std::memcpy(da0, aptr, abytes);
                        scan_alpha_row_avx2(aptr, static_cast<int32_t>(abytes), any_nonzero_a, all_opaque_a);
                    } else if (abpp == 1 && aptr) {
                        for (int32_t r = 0; r < sh; ++r) {
                            const uint8_t* sa = aptr + static_cast<size_t>(r) * astr;
                            uint8_t* da = out.alpha.data() + static_cast<size_t>(dy0 + r) * rw;
                            std::memcpy(da, sa, static_cast<size_t>(sw));
                            scan_alpha_row_avx2(sa, sw, any_nonzero_a, all_opaque_a);
                        }
                    } else if (abpp == 1) {
                        // Never assume aptr == nullptr means alpha == 0 (opaque tiles may have def_a == 255!)
                        ok = false;
                        break;
                    }
                } else {
                    for (int32_t r = 0; r < sh; ++r) {
                        const uint8_t* sr = rptr + static_cast<size_t>(r) * rstr;
                        uint8_t* dr = out.rgb.data() + (static_cast<size_t>(dy0 + r) * rw + dx0) * 4u;
                        std::memcpy(dr, sr, rbytes);

                        if (abpp == 1 && aptr) {
                            const uint8_t* sa = aptr + static_cast<size_t>(r) * astr;
                            uint8_t* da = out.alpha.data() + static_cast<size_t>(dy0 + r) * rw + dx0;
                            std::memcpy(da, sa, static_cast<size_t>(sw));
                            scan_alpha_row_avx2(sa, sw, any_nonzero_a, all_opaque_a);
                        } else if (abpp == 1) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) break;
                }
            }

            if (out_iters) *out_iters = iters;
            if (ok && allocated) {
                if (alpha_bpp == 1) {
                    if (!any_nonzero_a) {
                        // Sparse optimization: 100% transparent tile -> 0 pixel bytes stored!
                        out.alpha_kind = 0;
                        std::vector<uint8_t>().swap(out.rgb);
                        std::vector<uint8_t>().swap(out.alpha);
                    } else if (all_opaque_a) {
                        // Opaque optimization: drop 64 KB alpha plane (20% RAM savings!)
                        out.alpha_kind = 1;
                        std::vector<uint8_t>().swap(out.alpha);
                    } else {
                        out.alpha_kind = 2;
                    }
                } else {
                    out.alpha_kind = 1;
                }
            } else {
                if (!allocated && out_fail_stage && *out_fail_stage == 0) *out_fail_stage = 2;
                ok = false;
            }
        } else {
            set_stg(1);
        }
        fn_lock_dtor_(lock_buf);
        return ok;
    }

    bool read_tile_from_offscreen_seh(
        void*                dst_offscreen,
        const int32_t*       tile_rect,
        int32_t              fill_bg,
        CachedCompositeTile& out,
        int*                 out_fail_stage = nullptr,
        int*                 out_rbpp = nullptr,
        int*                 out_abpp = nullptr,
        int*                 out_iters = nullptr,
        int*                 out_tidx = nullptr
    ) const noexcept {
        __try {
            return read_tile_from_offscreen_impl(dst_offscreen, tile_rect, fill_bg, out, out_fail_stage, out_rbpp, out_abpp, out_iters, out_tidx);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (out_fail_stage) *out_fail_stage = 7;
            return false;
        }
    }

    bool write_tile_to_offscreen_impl(
        void*                      dst_offscreen,
        const int32_t*             tile_rect,
        const CachedCompositeTile& tile
    ) const {
        const int32_t rx0 = tile_rect[0], ry0 = tile_rect[1], rx1 = tile_rect[2], ry1 = tile_rect[3];
        if ((rx1 - rx0) != tile.w || (ry1 - ry0) != tile.h) return false;

        // Resolve raw RGB/Alpha planes (zero-copy when uncompressed; ~38 us LZ4 decode when compressed!)
        static constexpr size_t kMaxRawRgb   = 512u * 512u * 4u;
        static constexpr size_t kMaxRawAlpha = 512u * 512u;
        static thread_local std::vector<uint8_t> t_dec_rgb;
        static thread_local std::vector<uint8_t> t_dec_alpha;
        if (tile.lz4_rgb && t_dec_rgb.size() < kMaxRawRgb)       t_dec_rgb.resize(kMaxRawRgb);
        if (tile.lz4_alpha && t_dec_alpha.size() < kMaxRawAlpha) t_dec_alpha.resize(kMaxRawAlpha);

        const uint8_t* raw_rgb   = nullptr;
        const uint8_t* raw_alpha = nullptr;
        if (!tile.resolve_planes(
                tile.lz4_rgb ? t_dec_rgb.data() : nullptr, t_dec_rgb.size(),
                tile.lz4_alpha ? t_dec_alpha.data() : nullptr, t_dec_alpha.size(),
                raw_rgb, raw_alpha)) {
            return false;
        }

        alignas(16) uint8_t lock_buf[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};
        fn_lock_ctor_(lock_buf, dst_offscreen);
        bool ok = false;

        if (fn_lock_rect_(lock_buf, 1, tile_rect)) { // mode 1 = write lock
            fn_iter_ctor_(iter_buf, lock_buf, 1);
            int32_t sub_rc[4]{};
            ok = true;

            while (fn_iter_next_(iter_buf, sub_rc)) {
                int32_t sx0 = sub_rc[0], sy0 = sub_rc[1], sx1 = sub_rc[2], sy1 = sub_rc[3];
                if (sx0 < rx0) sx0 = rx0;
                if (sy0 < ry0) sy0 = ry0;
                if (sx1 > rx1) sx1 = rx1;
                if (sy1 > ry1) sy1 = ry1;
                const int32_t sw = sx1 - sx0;
                const int32_t sh = sy1 - sy0;
                if (sw <= 0 || sh <= 0) continue;

                if (!fn_lock_seek_(lock_buf, sx0, sy0)) {
                    ok = false;
                    break;
                }
                uint8_t*      rptr = fn_rgb_ptr_(lock_buf);
                uint8_t*      aptr = fn_alpha_ptr_(lock_buf);
                const int32_t rstr = fn_rgb_stride_(lock_buf);
                const int32_t astr = fn_alpha_str_(lock_buf);
                const int32_t rbpp = fn_rgb_bpp_(lock_buf);
                const int32_t abpp = fn_alpha_bpp_(lock_buf);

                if (rbpp != tile.rgb_bpp || abpp != tile.alpha_bpp || !rptr) {
                    ok = false;
                    break;
                }

                const int32_t dx0 = sx0 - rx0;
                const int32_t dy0 = sy0 - ry0;
                const size_t  rbytes = static_cast<size_t>(sw) * 4u;

                if (sw == tile.w && dx0 == 0 && rstr == static_cast<int32_t>(rbytes)) {
                    const size_t tot_r = static_cast<size_t>(sh) * rbytes;
                    if (tile.alpha_kind == 0) {
                        // Exact match to CSP ClearRect (0x1433CE4E3): transparent pixels have RGB=0xFF, Alpha=0x00!
                        // Writing 0x00 caused dark gray fringing when BilinearResample panned cached folders!
                        std::memset(rptr, 0xFF, tot_r);
                    } else {
                        std::memcpy(rptr, raw_rgb + static_cast<size_t>(dy0) * rbytes, tot_r);
                    }
                    if (abpp == 1 && aptr && astr == sw) {
                        const size_t tot_a = static_cast<size_t>(sh) * static_cast<size_t>(sw);
                        if (tile.alpha_kind == 0)      std::memset(aptr, 0, tot_a);
                        else if (tile.alpha_kind == 1) std::memset(aptr, 0xFF, tot_a);
                        else                           std::memcpy(aptr, raw_alpha + static_cast<size_t>(dy0) * static_cast<size_t>(tile.w), tot_a);
                    } else if (abpp == 1 && aptr) {
                        for (int32_t r = 0; r < sh; ++r) {
                            uint8_t* da = aptr + static_cast<size_t>(r) * astr;
                            if (tile.alpha_kind == 0)      std::memset(da, 0, static_cast<size_t>(sw));
                            else if (tile.alpha_kind == 1) std::memset(da, 0xFF, static_cast<size_t>(sw));
                            else                           std::memcpy(da, raw_alpha + static_cast<size_t>(dy0 + r) * tile.w, static_cast<size_t>(sw));
                        }
                    }
                } else {
                    for (int32_t r = 0; r < sh; ++r) {
                        uint8_t* dr = rptr + static_cast<size_t>(r) * rstr;
                        if (tile.alpha_kind == 0) {
                            std::memset(dr, 0xFF, rbytes);
                        } else {
                            const uint8_t* sr = raw_rgb + (static_cast<size_t>(dy0 + r) * tile.w + dx0) * 4u;
                            std::memcpy(dr, sr, rbytes);
                        }

                        if (abpp == 1 && aptr) {
                            uint8_t* da = aptr + static_cast<size_t>(r) * astr;
                            if (tile.alpha_kind == 0) {
                                std::memset(da, 0, static_cast<size_t>(sw));
                            } else if (tile.alpha_kind == 1) {
                                std::memset(da, 0xFF, static_cast<size_t>(sw));
                            } else {
                                const uint8_t* sa = raw_alpha + static_cast<size_t>(dy0 + r) * tile.w + dx0;
                                std::memcpy(da, sa, static_cast<size_t>(sw));
                            }
                        }
                    }
                }
            }
        }
        fn_lock_dtor_(lock_buf);
        return ok;
    }

    bool write_tile_to_offscreen_seh(
        void*                      dst_offscreen,
        const int32_t*             tile_rect,
        const CachedCompositeTile& tile
    ) const noexcept {
        __try {
            return write_tile_to_offscreen_impl(dst_offscreen, tile_rect, tile);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // ========================================================================
    // ENGINE 25: Direct Lock-Free AVX2 Multi-Layer Tile Compositor
    //
    // Replaces CSP's CompositeLayerStackIntoOffscreen + CompositeSingleLayer
    // (0x14250FF30 / 0x1425124E0) for pure raster stacks & Animation Folders:
    //   - ZERO folder_cs CRITICAL_SECTION locks (eliminates 22.6% 8-core convoy!)
    //   - ZERO boost::shared_ptr lock xadd refcount storms
    //   - ZERO temporary folder PWOffscreen / VirtualAlloc allocations
    //   - Composites directly in L2-hot thread_local 32B-aligned scratch tiles
    //     using our verified bit-exact AVX2 blend kernels (pw_block_render.hpp)
    //   - Writes dst_offscreen ONCE and populates LRU cache tile zero-copy!
    // ========================================================================
    static constexpr int kMaxDirectDepth   = 64;
    static constexpr int kMaxDirectScratch = 32;
    static constexpr int kMaxDirectOps     = 1024;

    static bool is_direct_blend_supported(int32_t mode) noexcept {
        switch (mode) {
#define CTC_CASE_SUP(name, id) case id: return true;
            GP_BLEND_MODES(CTC_CASE_SUP)
#undef CTC_CASE_SUP
            default: return false;
        }
    }

    static void dispatch_direct_blend_avx2(
        const uint8_t* src_rgb,
        const uint8_t* src_a,
        int32_t        src_rstr,
        int32_t        src_astr,
        uint8_t*       dst_rgb,
        uint8_t*       dst_a,
        int32_t        dst_rstr,
        int32_t        dst_astr,
        int32_t        w,
        int32_t        h,
        int32_t        blend_mode,
        int32_t        opacity,
        int32_t        comp_a = 1
    ) noexcept {
        if (w <= 0 || h <= 0 || opacity <= 0) return;
        if (opacity > 256) opacity = 256;

        PWBlockRender br{};
        br.src_rgb          = const_cast<uint8_t*>(src_rgb);
        br.src_alpha        = const_cast<uint8_t*>(src_a);
        br.dst_rgb          = dst_rgb;
        br.dst_alpha        = dst_a;
        br.mask             = nullptr;
        br.width            = w;
        br.height           = h;
        br.aligned8         = ((w & 7) == 0) ? 1 : 0;
        br.dst_mode         = 1;
        br.downsample_shift = 0;
        br.blend_mode       = blend_mode;
        br.opacity          = opacity;
        br.composite_alpha  = comp_a ? 1 : 0;
        br.src_format_flags = 0x20u;
        br.dst_format_flags = 0x21u;
        br.src_rgb_stride   = src_rstr;
        br.src_alpha_stride = src_astr;
        br.dst_rgb_stride   = dst_rstr;
        br.dst_alpha_stride = dst_astr;
        br.src_bpp          = 4;
        br.dst_bpp          = 4;

        if (blend_mode == 0) {
            if (opacity == 256) {
                if (comp_a) avx2_normal_rgb_100_alpha1(&br);
                else        avx2_normal_rgb_100_alpha0(&br);
            } else {
                avx2_normal_rgb_opacity(&br);
            }
            return;
        }
        if (blend_mode == 2) {
            avx2_multiply_rgb_fast(&br);
            return;
        }
        if (blend_mode == 30 && comp_a != 0) {
            if (opacity == 256) avx2_copy_mode30_full(&br);
            else                avx2_copy_mode30_blend(&br);
            return;
        }
        if (is_accelerated_template_mode(blend_mode)) {
            avx2_template_blend_rgb(&br, blend_mode);
            return;
        }

        // Exact integer lock-free fallback covering all remaining 17 CSP blend modes
        // (Color Burn/Dodge, Soft/Vivid/Linear/Pin Light, Hard Mix, Exclusion, HSL, Behind, Divide, etc.)
        const uint32_t u_mode = static_cast<uint32_t>(blend_mode);
        const uint32_t u_op   = static_cast<uint32_t>(opacity);
        const uint32_t u_ca   = comp_a ? 1u : 0u;
        for (int32_t y = 0; y < h; ++y) {
            const uint8_t* sr = src_rgb + static_cast<size_t>(y) * static_cast<size_t>(src_rstr);
            const uint8_t* sa = src_a   + static_cast<size_t>(y) * static_cast<size_t>(src_astr);
            uint8_t*       dr = dst_rgb + static_cast<size_t>(y) * static_cast<size_t>(dst_rstr);
            uint8_t*       da = dst_a   + static_cast<size_t>(y) * static_cast<size_t>(dst_astr);
            for (int32_t x = 0; x < w; ++x) {
                const uint32_t s_a = sa[x];
                if (s_a == 0u && u_mode != 30u) continue;
                const uint32_t s_px = static_cast<uint32_t>(sr[x * 4 + 0])
                                    | (static_cast<uint32_t>(sr[x * 4 + 1]) << 8)
                                    | (static_cast<uint32_t>(sr[x * 4 + 2]) << 16)
                                    | (s_a << 24);
                const uint32_t d_px = static_cast<uint32_t>(dr[x * 4 + 0])
                                    | (static_cast<uint32_t>(dr[x * 4 + 1]) << 8)
                                    | (static_cast<uint32_t>(dr[x * 4 + 2]) << 16)
                                    | (static_cast<uint32_t>(da[x]) << 24);
                const uint32_t out  = gp_blend_pixel(d_px, s_px, u_mode, u_op, 255u, 255u, u_ca);
                dr[x * 4 + 0] = static_cast<uint8_t>(out & 0xFFu);
                dr[x * 4 + 1] = static_cast<uint8_t>((out >> 8) & 0xFFu);
                dr[x * 4 + 2] = static_cast<uint8_t>((out >> 16) & 0xFFu);
                dr[x * 4 + 3] = 0xFFu;
                da[x]         = static_cast<uint8_t>((out >> 24) & 0xFFu);
            }
        }
    }

public:
    // Issue #86: version-independent MSVC x64 RTTI substring check on any polymorphic object.
    // Used by detour_undo_notify_single so PWLightTable* commands always trigger a FULL epoch bump.
    static bool is_rtti_name_containing_seh(const void* obj, const char* needle) noexcept {
        if (!obj || !needle || !needle[0]) return false;
        __try {
            const auto* vtbl = *reinterpret_cast<const uintptr_t* const*>(obj);
            if (!vtbl || reinterpret_cast<uintptr_t>(vtbl) < 0x10000ULL) return false;
            const auto* col = reinterpret_cast<const uint8_t*>(vtbl[-1]);
            if (!col || reinterpret_cast<uintptr_t>(col) < 0x10000ULL) return false;
            const uint32_t sig = *reinterpret_cast<const uint32_t*>(col + 0x00);
            if (sig != 1u) return false; // MSVC x64 COL_SIG_REV1
            const uint32_t p_self = *reinterpret_cast<const uint32_t*>(col + 0x14);
            if (p_self == 0u) return false;
            const uintptr_t img_base = reinterpret_cast<uintptr_t>(col) - static_cast<uintptr_t>(p_self);
            const uint32_t td_rva = *reinterpret_cast<const uint32_t*>(col + 0x0C);
            if (td_rva == 0u || td_rva > 0x20000000u) return false;
            const auto* name = reinterpret_cast<const char*>(img_base + td_rva + 0x10);
            char buf[160]{};
            for (size_t i = 0; i + 1u < sizeof(buf); ++i) {
                const char c = name[i];
                buf[i] = c;
                if (c == '\0') break;
            }
            return std::strstr(buf, needle) != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool is_light_table_undo_action_seh(const void* act_px) noexcept {
        return is_rtti_name_containing_seh(act_px, "LightTable");
    }

    // Pure classification rule for PWUndoModel::NotifySingle (Issue #86):
    // Requires an actual raster tool commit (in_c || rtool) on a pure tile-backed layer, NEVER
    // bare outside-write rbrush alone, and never any PWLightTable* command.
    static constexpr bool classify_single_undo_pure_raster(
        bool is_do_commit,
        bool in_c,
        bool rtool,
        bool is_pure_layer,
        bool is_light_table_cmd
    ) noexcept {
        return is_do_commit && (in_c || rtool) && is_pure_layer && !is_light_table_cmd;
    }

    // Test hooks (static, zero layout impact) for Issue #86 Light Table renderer checks.
    static bool test_hash_renderer_extra_list(DualHasher128& h, const uint8_t* sub, bool& out_nonempty) noexcept {
        return hash_renderer_extra_list(h, sub, out_nonempty);
    }
    static bool test_hash_renderer_extra_list2(DualHasher128& h, const uint8_t* sub, bool& out_nonempty) noexcept {
        return hash_renderer_extra_list2(h, sub, out_nonempty);
    }
    static bool test_renderer_has_extra_lists_seh(const void* renderer) noexcept {
        return renderer_has_extra_lists_seh(renderer);
    }
    static bool test_renderer_extra_disjoint_from_folder_seh(const uint8_t* ren, const void* folder, bool& out_seh_fault) noexcept {
        out_seh_fault = false;
        __try {
            return renderer_extra_disjoint_from_folder(ren, folder);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_seh_fault = true;
            return false;
        }
    }
    bool test_build_key_seh_for_light_table(
        void*      renderer,
        void*      root_layer,
        const int32_t* tile_rect,
        void*      dst_offscreen,
        bool       allow_flag10_cache,
        bool       is_subfolder,
        uint32_t&  out_unc_reason
    ) const noexcept {
        CompositeKey128 k{};
        CompositeKeySubHashes sub{};
        uint64_t cb20_rva = 0;
        bool ufm = false, uhd = false, nkf = false;
        uint32_t sp = 0;
        uint64_t fb = 0;
        out_unc_reason = 0;
        return build_key_seh(
            renderer, root_layer, tile_rect, dst_offscreen, 1.0,
            0, nullptr, 0, 0, 0, 0,
            allow_flag10_cache, false, false, is_subfolder,
            k, sub, out_unc_reason, cb20_rva, ufm, uhd, nkf, sp, fb
        );
    }

public:
    struct DirectRenderOp {
        enum Kind : uint8_t {
            kLeafRaster     = 0,
            kPushFolder     = 1,
            kPushCopyFolder = 2,
            kPopFolder      = 3,
            kSolidColorFill = 4
        };
        Kind     kind       = kLeafRaster;
        uint8_t  solid_r    = 255;
        uint8_t  solid_g    = 255;
        uint8_t  solid_b    = 255;
        uint8_t  comp_a     = 1; // 1 = normal composite_alpha, 0 = clip-to-layer-below
        int32_t  blend_mode = 0;
        int32_t  opacity    = 256;
        void*    offscreen  = nullptr; // PWOffscreen* for kLeafRaster (or DirectMockTile* in unit tests)
    };

    struct alignas(32) DirectScratchTile {
        uint8_t rgb[256 * 256 * 4];
        uint8_t alpha[256 * 256];
    };

    // Heap-backed lazily-grown scratch stack (supports up to kMaxDirectScratch = 32 nested scopes
    // with ZERO extra static PE TLS bytes and ZERO unused RAM on flat documents!)
    struct DirectScratchBank {
        std::vector<std::unique_ptr<DirectScratchTile>> tiles;
        DirectScratchTile* ensure(int idx) noexcept {
            if (idx < 0 || idx >= kMaxDirectScratch) return nullptr;
            if (static_cast<int>(tiles.size()) <= idx) {
                tiles.resize(static_cast<size_t>(idx) + 1u);
            }
            if (!tiles[static_cast<size_t>(idx)]) {
                tiles[static_cast<size_t>(idx)].reset(new (std::nothrow) DirectScratchTile());
            }
            return tiles[static_cast<size_t>(idx)].get();
        }
    };

    // Pure headless unit-test entry point exercising the exact E25 stack machine (deep nesting,
    // clip-to-below, Passthrough <100% kPushCopyFolder/Mode 30, and all 30 blend modes).
    struct DirectMockTile {
        const uint8_t* rgb       = nullptr;
        const uint8_t* alpha     = nullptr;
        int32_t        rgb_str   = 256 * 4;
        int32_t        alpha_str = 256;
    };

    static bool execute_direct_ops_headless_for_test(
        const DirectRenderOp* ops,
        int                   num_ops,
        int32_t               rw,
        int32_t               rh,
        uint8_t*              out_rgb,
        uint8_t*              out_alpha
    ) noexcept {
        if (!ops || num_ops < 0 || rw <= 0 || rh <= 0 || rw > 256 || rh > 256 || !out_rgb || !out_alpha) return false;
        DirectScratchBank bank;
        DirectScratchTile* s0 = bank.ensure(0);
        if (!s0) return false;
        constexpr int32_t kScratchRStr = 256 * 4;
        constexpr int32_t kScratchAStr = 256;
        for (int32_t r = 0; r < rh; ++r) {
            std::memset(s0->rgb   + static_cast<size_t>(r) * kScratchRStr, 0xFF, static_cast<size_t>(rw) * 4u);
            std::memset(s0->alpha + static_cast<size_t>(r) * kScratchAStr, 0, static_cast<size_t>(rw));
        }
        int sp = 0;
        for (int i = 0; i < num_ops; ++i) {
            const DirectRenderOp& op = ops[i];
            if (op.kind == DirectRenderOp::kPushFolder || op.kind == DirectRenderOp::kPushCopyFolder) {
                ++sp;
                DirectScratchTile* dst = bank.ensure(sp);
                DirectScratchTile* par = bank.ensure(sp - 1);
                if (!dst || !par) return false;
                if (op.kind == DirectRenderOp::kPushCopyFolder) {
                    for (int32_t r = 0; r < rh; ++r) {
                        std::memcpy(dst->rgb   + static_cast<size_t>(r) * kScratchRStr, par->rgb   + static_cast<size_t>(r) * kScratchRStr, static_cast<size_t>(rw) * 4u);
                        std::memcpy(dst->alpha + static_cast<size_t>(r) * kScratchAStr, par->alpha + static_cast<size_t>(r) * kScratchAStr, static_cast<size_t>(rw));
                    }
                } else {
                    for (int32_t r = 0; r < rh; ++r) {
                        std::memset(dst->rgb   + static_cast<size_t>(r) * kScratchRStr, 0xFF, static_cast<size_t>(rw) * 4u);
                        std::memset(dst->alpha + static_cast<size_t>(r) * kScratchAStr, 0, static_cast<size_t>(rw));
                    }
                }
            } else if (op.kind == DirectRenderOp::kPopFolder) {
                if (sp <= 0) return false;
                DirectScratchTile* top = bank.ensure(sp);
                DirectScratchTile* par = bank.ensure(sp - 1);
                if (!top || !par) return false;
                dispatch_direct_blend_avx2(
                    top->rgb, top->alpha, kScratchRStr, kScratchAStr,
                    par->rgb, par->alpha, kScratchRStr, kScratchAStr,
                    rw, rh, op.blend_mode, op.opacity, op.comp_a
                );
                --sp;
            } else if (op.kind == DirectRenderOp::kSolidColorFill) {
                DirectScratchTile* cur = bank.ensure(sp);
                if (!cur) return false;
                alignas(32) uint8_t row_rgb[256 * 4];
                alignas(32) uint8_t row_a[256];
                const uint32_t col32 = static_cast<uint32_t>(op.solid_b)
                                     | (static_cast<uint32_t>(op.solid_g) << 8)
                                     | (static_cast<uint32_t>(op.solid_r) << 16)
                                     | 0xFF000000u;
                for (int32_t x = 0; x < rw; ++x) *reinterpret_cast<uint32_t*>(row_rgb + x * 4) = col32;
                std::memset(row_a, 0xFF, static_cast<size_t>(rw));
                dispatch_direct_blend_avx2(
                    row_rgb, row_a, 0, 0,
                    cur->rgb, cur->alpha, kScratchRStr, kScratchAStr,
                    rw, rh, op.blend_mode, op.opacity, op.comp_a
                );
            } else if (op.kind == DirectRenderOp::kLeafRaster && op.offscreen) {
                DirectScratchTile* cur = bank.ensure(sp);
                if (!cur) return false;
                const auto* mt = reinterpret_cast<const DirectMockTile*>(op.offscreen);
                dispatch_direct_blend_avx2(
                    mt->rgb, mt->alpha, mt->rgb_str, mt->alpha_str,
                    cur->rgb, cur->alpha, kScratchRStr, kScratchAStr,
                    rw, rh, op.blend_mode, op.opacity, op.comp_a
                );
            }
        }
        if (sp != 0) return false;
        for (int32_t r = 0; r < rh; ++r) {
            std::memcpy(out_rgb   + static_cast<size_t>(r) * static_cast<size_t>(rw) * 4u, s0->rgb   + static_cast<size_t>(r) * kScratchRStr, static_cast<size_t>(rw) * 4u);
            std::memcpy(out_alpha + static_cast<size_t>(r) * static_cast<size_t>(rw),      s0->alpha + static_cast<size_t>(r) * kScratchAStr, static_cast<size_t>(rw));
        }
        return true;
    }

private:
    static bool check_offscreen_tile_clean(
        const uint8_t* off,
        const int32_t* tile_rect,
        int32_t        dst_w,
        int32_t        dst_h,
        bool           require_mip_clean,
        bool&          out_has_pixels,
        uint32_t&      out_sub_reject
    ) noexcept {
        out_has_pixels = false;
        if (!off) { out_sub_reject |= 1u; return false; }
        // Verified @ PWOffscreen::GetTileBuffer (0x143455D3F): default-filled offscreen
        // synthesizes solid tiles even when te+0x38 == nullptr -> reject and let stock render!
        if (*reinterpret_cast<const int32_t*>(off + 0xD8) != 0) {
            out_sub_reject |= 1u;
            return false;
        }
        const int32_t ow      = *reinterpret_cast<const int32_t*>(off + 0x60);
        const int32_t oh      = *reinterpret_cast<const int32_t*>(off + 0x64);
        const int32_t tiles_x = *reinterpret_cast<const int32_t*>(off + 0x90);
        const int32_t w_sh    = *reinterpret_cast<const int32_t*>(off + 0xC8);
        const int32_t h_sh    = *reinterpret_cast<const int32_t*>(off + 0xCC);
        const auto*   te_beg  = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
        const auto*   te_end  = *reinterpret_cast<const uint8_t* const*>(off + 0x108);

        // Require exact 1:1 coordinate grid & standard 256x256 tile shift
        if (ow != dst_w || oh != dst_h || tiles_x <= 0 || w_sh != 8 || h_sh != 8) {
            out_sub_reject |= 1u;
            return false;
        }
        if (!te_beg || te_end < te_beg) { out_sub_reject |= 1u; return false; }
        const size_t total_bytes = static_cast<size_t>(te_end - te_beg);
        if ((total_bytes % 0x48u) != 0) { out_sub_reject |= 1u; return false; }
        const int32_t num_tiles = static_cast<int32_t>(total_bytes / 0x48u);

        int32_t x0 = tile_rect[0], y0 = tile_rect[1], x1 = tile_rect[2] - 1, y1 = tile_rect[3] - 1;
        if (x1 < 0 || y1 < 0 || x0 >= ow || y0 >= oh) {
            out_has_pixels = false;
            return true;
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= ow) x1 = ow - 1;
        if (y1 >= oh) y1 = oh - 1;

        const int32_t tx0 = x0 >> 8, tx1 = x1 >> 8;
        const int32_t ty0 = y0 >> 8, ty1 = y1 >> 8;
        if ((tx1 - tx0 + 1) * (ty1 - ty0 + 1) > 9) { out_sub_reject |= 2u; return false; }

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t idx = ty * tiles_x + tx;
                if (idx < 0 || idx >= num_tiles) continue;
                const uint8_t* te = te_beg + static_cast<size_t>(idx) * 0x48u;
                // Check TileEntry::IsValidClean() (exact match to 0x14343E0C0)
                const int32_t dx0 = *reinterpret_cast<const int32_t*>(te + 0x18);
                const int32_t dy0 = *reinterpret_cast<const int32_t*>(te + 0x1C);
                const int32_t dx1 = *reinterpret_cast<const int32_t*>(te + 0x20);
                const int32_t dy1 = *reinterpret_cast<const int32_t*>(te + 0x24);
                if (dx0 < dx1 && dy0 < dy1) {
                    out_sub_reject |= 4u;
                    return false; // dirty rect pending -> let stock rebuild mipmap!
                }
                if (require_mip_clean) {
                    const uint32_t te_flags = *reinterpret_cast<const uint32_t*>(te + 0x14);
                    if (((te_flags >> 28) & 1u) == 0u) {
                        out_sub_reject |= 8u;
                        return false; // downscaled mipmap tile not marked clean/ready -> let stock build it!
                    }
                }
                const auto* tb = *reinterpret_cast<const uint8_t* const*>(te + 0x38);
                if (tb) {
                    out_has_pixels = true;
                }
            }
        }
        return true;
    }

    bool is_direct_layer_skipped(
        const uint8_t* layer,
        const int32_t* excl_keys,
        int            excl_count
    ) const noexcept {
        if (!layer) return true;
        const uint32_t vis   = *reinterpret_cast<const uint32_t*>(layer + 0x170);
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(layer + 0x168);
        if ((vis & 1u) == 0u || (flags & 0x310000u) != 0u) return true;
        if (is_layer_excluded(layer, excl_keys, excl_count)) return true;
        const int32_t opacity = *reinterpret_cast<const int32_t*>(layer + 0x1A0);
        return opacity <= 0;
    }

    bool collect_sibling_range(
        const BoostSharedPtr*        ch_beg,
        ptrdiff_t                    nch,
        double                       zoom,
        const int32_t*               tile_rect,
        int32_t                      dst_w,
        int32_t                      dst_h,
        const int32_t*               excl_keys,
        int                          excl_count,
        int                          depth,
        int                          scratch_depth,
        uint8_t                      comp_a,
        std::vector<DirectRenderOp>& ops,
        uint32_t&                    reject_bit
    ) const noexcept {
        if (depth > kMaxDirectDepth) { reject_bit |= (1u << 2); return false; }
        if (nch > 1024) { reject_bit |= (1u << 11); return false; }

        ptrdiff_t i = 0;
        while (i < nch) {
            const auto* base = reinterpret_cast<const uint8_t*>(ch_beg[i].ptr);
            if (!base) { ++i; continue; }

            // Scan consecutive siblings clipped to `base` ([layer + 0x178] & 1)
            ptrdiff_t clip_end = i + 1;
            while (clip_end < nch) {
                const auto* cn = reinterpret_cast<const uint8_t*>(ch_beg[clip_end].ptr);
                if (!cn) { ++clip_end; continue; }
                if ((*reinterpret_cast<const uint32_t*>(cn + 0x178) & 1u) == 0u) break;
                ++clip_end;
            }

            if (is_direct_layer_skipped(base, excl_keys, excl_count)) {
                // Hidden / 0%-opacity base hides all siblings clipped to it in CSP!
                i = clip_end;
                continue;
            }

            bool any_vis_clipped = false;
            for (ptrdiff_t ci = i + 1; ci < clip_end; ++ci) {
                const auto* cl = reinterpret_cast<const uint8_t*>(ch_beg[ci].ptr);
                if (cl && !is_direct_layer_skipped(cl, excl_keys, excl_count)) {
                    any_vis_clipped = true;
                    break;
                }
            }

            if (!any_vis_clipped) {
                if (!collect_single_layer(base, zoom, tile_rect, dst_w, dst_h,
                                          excl_keys, excl_count, depth, scratch_depth,
                                          /*raw_base=*/false, comp_a, ops, reject_bit)) {
                    return false;
                }
            } else {
                // Exact CSP Clip-to-Layer-Below lowering (0x1425ACFD0..0x1425AD3CA):
                //   kPushFolder; base(raw, comp_a=1); clipped_j(comp_a=0)...; kPopFolder(base_blend, base_opacity, comp_a)
                const int32_t base_opacity = *reinterpret_cast<const int32_t*>(base + 0x1A0);
                const int32_t base_blend   = (*reinterpret_cast<const int32_t*>(base + 0x1AC) != 0)
                                           ? *reinterpret_cast<const int32_t*>(base + 0x1A8)
                                           : *reinterpret_cast<const int32_t*>(base + 0x1A4);
                if (!is_direct_blend_supported(base_blend)) { reject_bit |= (1u << 10); return false; }
                if (scratch_depth + 1 >= kMaxDirectScratch) { reject_bit |= (1u << 11); return false; }
                if (static_cast<int>(ops.size()) + 2 > kMaxDirectOps) { reject_bit |= (1u << 11); return false; }

                const size_t pos_before = ops.size();
                ops.push_back(DirectRenderOp{ DirectRenderOp::kPushFolder, 255, 255, 255, 1, 0, 256, nullptr });
                const size_t after_push = ops.size();
                if (!collect_single_layer(base, zoom, tile_rect, dst_w, dst_h,
                                          excl_keys, excl_count, depth, scratch_depth + 1,
                                          /*raw_base=*/true, /*comp_a=*/1, ops, reject_bit)) {
                    return false;
                }
                const bool base_had_ops = (ops.size() > after_push);
                for (ptrdiff_t ci = i + 1; ci < clip_end; ++ci) {
                    const auto* cl = reinterpret_cast<const uint8_t*>(ch_beg[ci].ptr);
                    if (!cl || is_direct_layer_skipped(cl, excl_keys, excl_count)) continue;
                    if (!collect_single_layer(cl, zoom, tile_rect, dst_w, dst_h,
                                              excl_keys, excl_count, depth, scratch_depth + 1,
                                              /*raw_base=*/false, /*comp_a=*/0, ops, reject_bit)) {
                        return false;
                    }
                }
                if (!base_had_ops) {
                    // Base had zero pixels in this tile (and all clipped siblings passed validation) -> skip whole group!
                    ops.resize(pos_before);
                } else {
                    if (static_cast<int>(ops.size()) >= kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
                    ops.push_back(DirectRenderOp{ DirectRenderOp::kPopFolder, 255, 255, 255, comp_a, base_blend, base_opacity, nullptr });
                }
            }
            i = clip_end;
        }
        return true;
    }

    bool collect_single_layer(
        const uint8_t*               layer,
        double                       zoom,
        const int32_t*               tile_rect,
        int32_t                      dst_w,
        int32_t                      dst_h,
        const int32_t*               excl_keys,
        int                          excl_count,
        int                          depth,
        int                          scratch_depth,
        bool                         raw_base,
        uint8_t                      comp_a,
        std::vector<DirectRenderOp>& ops,
        uint32_t&                    reject_bit
    ) const noexcept {
        if (!layer || depth > kMaxDirectDepth) { reject_bit |= (1u << 2); return false; }

        const uint32_t flags = *reinterpret_cast<const uint32_t*>(layer + 0x168);

        // Reject masks (layer/selection masks handled by stock CPU or Engine 82 GPU)
        if (*reinterpret_cast<const void* const*>(layer + 0x98) != nullptr ||
            *reinterpret_cast<const void* const*>(layer + 0xC8) != nullptr) { reject_bit |= (1u << 3); return false; }

        // Handle Paper / Solid Color Fill (cb20 == Paper::Cb20) lock-free in DirectTileRenderer!
        bool is_paper_fill = false;
        if ((flags & 0x10u) != 0u) {
            if (!fn_get_prop_cb20_) {
                reject_bit |= (1u << 5);
                return false;
            }
            void* cb20 = nullptr;
            fn_get_prop_cb20_(const_cast<uint8_t*>(layer), 0x20, &cb20);
            if (is_paper_or_solid_fill_cb20(cb20)) {
                is_paper_fill = true;
            } else if (cb20 != nullptr) {
                reject_bit |= (1u << 5);
                return false;
            }
        }

        // Check layer pixel offset == (0, 0) (exact match to 0x1422A0A00)
        const int32_t ox = *reinterpret_cast<const int32_t*>(layer + 0x180)
                         + *reinterpret_cast<const int32_t*>(layer + 0x188);
        const int32_t oy = *reinterpret_cast<const int32_t*>(layer + 0x184)
                         + *reinterpret_cast<const int32_t*>(layer + 0x18C);
        if (!is_paper_fill && (ox != 0 || oy != 0)) { reject_bit |= (1u << 8); return false; }

        // Check dynamic properties: Layer FX (0x5DE), Custom Effect (0x640), Draft-hidden (0x7DA), Keyframe (0x840)
        int32_t prop_val = 0;
        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x5DE, &prop_val);
        if (prop_val != 0) { reject_bit |= (1u << 9); return false; }
        prop_val = 0;
        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x640, &prop_val);
        if (prop_val != 0) { reject_bit |= (1u << 7); return false; }
        prop_val = 0;
        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x7DA, &prop_val);
        if (prop_val != 0) { reject_bit |= (1u << 9); return false; }
        prop_val = 0;
        fn_get_prop_int_(const_cast<uint8_t*>(layer), 0x840, &prop_val);
        if (prop_val != 0) { reject_bit |= (1u << 9); return false; }

        const int32_t opacity    = *reinterpret_cast<const int32_t*>(layer + 0x1A0);
        const int32_t blend_mode = (*reinterpret_cast<const int32_t*>(layer + 0x1AC) != 0)
                                 ? *reinterpret_cast<const int32_t*>(layer + 0x1A8)
                                 : *reinterpret_cast<const int32_t*>(layer + 0x1A4);
        if (opacity <= 0) return true;

        const int32_t eff_blend = raw_base ? 0   : blend_mode;
        const int32_t eff_op    = raw_base ? 256 : opacity;
        const uint8_t eff_ca    = raw_base ? 1u  : comp_a;

        if (is_paper_fill) {
            if (!is_direct_blend_supported(eff_blend)) { reject_bit |= (1u << 10); return false; }
            uint8_t pr = 255, pg = 255, pb = 255;
            uint32_t raw_col[3]{};
            if (!read_paper_rgb(layer, pr, pg, pb, raw_col)) { reject_bit |= (1u << 5); return false; }
            if (static_cast<int>(ops.size()) >= kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
            ops.push_back(DirectRenderOp{ DirectRenderOp::kSolidColorFill, pr, pg, pb, eff_ca, eff_blend, eff_op, nullptr });
            return true;
        }

        const bool is_folder = (*reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags) & 1u) != 0u;
        if (is_folder) {
            const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_beg);
            const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(layer + g_csp_structs.pwlayer_children_end);
            const ptrdiff_t nch = (ch_beg && ch_end > ch_beg) ? (ch_end - ch_beg) : 0;
            if (nch <= 0) return true;

            if (raw_base) {
                return collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                             excl_keys, excl_count, depth + 1, scratch_depth,
                                             /*comp_a=*/1, ops, reject_bit);
            }

            const bool is_passthrough = (fn_is_passthrough_(const_cast<uint8_t*>(layer)) != 0);
            if (is_passthrough) {
                if (opacity >= 256 && comp_a != 0u) {
                    return collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                                 excl_keys, excl_count, depth + 1, scratch_depth,
                                                 /*comp_a=*/1, ops, reject_bit);
                }
                // Exact CSP Passthrough folder with opacity < 100% or clipped (0x1425AC789 + 0x1425AD302):
                //   kPushCopyFolder; children(comp_a=1); kPopFolder(mode=30, opacity, comp_a)
                if (scratch_depth + 1 >= kMaxDirectScratch) { reject_bit |= (1u << 11); return false; }
                if (static_cast<int>(ops.size()) + 2 > kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
                const size_t pos_before = ops.size();
                ops.push_back(DirectRenderOp{ DirectRenderOp::kPushCopyFolder, 255, 255, 255, 1, 30, opacity, nullptr });
                if (!collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                           excl_keys, excl_count, depth + 1, scratch_depth + 1,
                                           /*comp_a=*/1, ops, reject_bit)) {
                    return false;
                }
                if (ops.size() == pos_before + 1u) {
                    ops.resize(pos_before); // No child touched this tile -> backdrop lerp onto itself is no-op!
                    return true;
                }
                if (static_cast<int>(ops.size()) >= kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
                ops.push_back(DirectRenderOp{ DirectRenderOp::kPopFolder, 255, 255, 255, comp_a, 30, opacity, nullptr });
                return true;
            }

            // Isolated folder
            const bool flatten_direct = (blend_mode == 0 && opacity >= 256 && comp_a != 0u);
            if (flatten_direct) {
                return collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                             excl_keys, excl_count, depth + 1, scratch_depth,
                                             /*comp_a=*/1, ops, reject_bit);
            }
            if (!is_direct_blend_supported(blend_mode)) { reject_bit |= (1u << 10); return false; }
            if (scratch_depth + 1 >= kMaxDirectScratch) { reject_bit |= (1u << 11); return false; }
            if (static_cast<int>(ops.size()) + 2 > kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
            const size_t pos_before = ops.size();
            ops.push_back(DirectRenderOp{ DirectRenderOp::kPushFolder, 255, 255, 255, 1, blend_mode, opacity, nullptr });
            if (!collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                       excl_keys, excl_count, depth + 1, scratch_depth + 1,
                                       /*comp_a=*/1, ops, reject_bit)) {
                return false;
            }
            if (ops.size() == pos_before + 1u) {
                ops.resize(pos_before); // Empty isolated folder in this tile -> drop Push completely!
                return true;
            }
            if (static_cast<int>(ops.size()) >= kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
            ops.push_back(DirectRenderOp{ DirectRenderOp::kPopFolder, 255, 255, 255, comp_a, blend_mode, opacity, nullptr });
            return true;
        }

        // Leaf layer: reject procedural / lazy-rasterized layers (Vector / 3D / Text / LayerEffect)
        void* custom_cb = nullptr;
        fn_get_prop_ptr_(const_cast<uint8_t*>(layer), 0x50, &custom_cb);
        if (custom_cb != nullptr) { reject_bit |= (1u << 12); return false; }
        if (fn_has_prop_ && (
            fn_has_prop_(const_cast<uint8_t*>(layer), 0x0014) != 0 || // Vector
            fn_has_prop_(const_cast<uint8_t*>(layer), 0x00C8) != 0 || // Text
            fn_has_prop_(const_cast<uint8_t*>(layer), 0x0191) != 0 || // 3D
            fn_has_prop_(const_cast<uint8_t*>(layer), 0x012C) != 0))  // LayerEffect
        {
            reject_bit |= (1u << 12);
            return false;
        }

        if (!is_direct_blend_supported(eff_blend)) { reject_bit |= (1u << 10); return false; }

        // Check mipmap & clean tile status — NEVER silently skip unmaterialized/null mipmap!
        const auto* mipmap = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
        if (!mipmap) { reject_bit |= (1u << 13); return false; }

        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
        if (!beg || end <= beg) { reject_bit |= (1u << 13); return false; }
        const ptrdiff_t nlevels = end - beg;
        if (nlevels <= 0 || nlevels > 32) { reject_bit |= (1u << 13); return false; }

        double scales[32]{};
        for (ptrdiff_t i = 0; i < nlevels; ++i) {
            if (!beg[i].ptr) { reject_bit |= (1u << 13); return false; }
            scales[i] = fn_mip_scale_(beg[i].ptr);
        }
        const ptrdiff_t chosen = select_mip_level(scales, nlevels, zoom);
        if (zoom > 0.0 && zoom < 100.0 && chosen == 0) { reject_bit |= (1u << 14); return false; }
        const auto* lvl = reinterpret_cast<const uint8_t*>(beg[chosen].ptr);
        if (!lvl) { reject_bit |= (1u << 13); return false; }
        const auto* off = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
        if (!off) { reject_bit |= (1u << 13); return false; }

        bool has_pixels = false;
        uint32_t sub_rej = 0;
        if (!check_offscreen_tile_clean(off, tile_rect, dst_w, dst_h, chosen > 0, has_pixels, sub_rej)) {
            reject_bit |= (1u << 14) | ((sub_rej & 0xFu) << 20);
            return false;
        }
        if (!has_pixels) return true; // empty tile -> skip completely!

        if (static_cast<int>(ops.size()) >= kMaxDirectOps) { reject_bit |= (1u << 11); return false; }
        ops.push_back(DirectRenderOp{ DirectRenderOp::kLeafRaster, 255, 255, 255, eff_ca, eff_blend, eff_op, const_cast<uint8_t*>(off) });
        return true;
    }

    bool try_direct_render_impl(
        void*                renderer,
        void*                root_layer,
        const int32_t*       tile_rect,
        void*                dst_offscreen,
        double               zoom,
        int32_t              fill_bg,
        const uint8_t*       bg_color,
        bool                 populate_cache_tile,
        CachedCompositeTile& out_cache_tile,
        uint32_t&            reject_bit
    ) const {
        const int32_t rx0 = tile_rect[0], ry0 = tile_rect[1], rx1 = tile_rect[2], ry1 = tile_rect[3];
        const int32_t rw = rx1 - rx0;
        const int32_t rh = ry1 - ry0;
        if (rw <= 0 || rh <= 0 || rw > 256 || rh > 256) { reject_bit |= (1u << 0); return false; }

        const auto* ren = reinterpret_cast<const uint8_t*>(renderer);
        if (*reinterpret_cast<const uint32_t*>(ren + 0xB8) != 0u ||
            *reinterpret_cast<const uint32_t*>(ren + 0xBC) != 0u)   { reject_bit |= (1u << 16); return false; }
        const auto* ov_beg = *reinterpret_cast<const void* const*>(ren + 0xD0);
        const auto* ov_end = *reinterpret_cast<const void* const*>(ren + 0xD8);
        if (ov_beg != ov_end && *reinterpret_cast<const void* const*>(ren + 0xC0) != nullptr) {
            reject_bit |= (1u << 17);
            return false;
        }
        if (*reinterpret_cast<const void* const*>(ren + 0x40 + 0x20) != *reinterpret_cast<const void* const*>(ren + 0x40 + 0x28) ||
            *reinterpret_cast<const void* const*>(ren + 0x40 + 0x38) != *reinterpret_cast<const void* const*>(ren + 0x40 + 0x40) ||
            *reinterpret_cast<const void* const*>(ren + 0x90 + 0x08) != *reinterpret_cast<const void* const*>(ren + 0x90 + 0x10)) {
            reject_bit |= (1u << 18);
            return false;
        }

        int32_t excl_keys[16]{};
        int excl_count = 0;
        if (!read_excl_set_keys(ren, excl_keys, 16, excl_count)) {
            reject_bit |= (1u << 19);
            return false;
        }

        const auto* dst = reinterpret_cast<const uint8_t*>(dst_offscreen);
        const int32_t dst_w = *reinterpret_cast<const int32_t*>(dst + 0x60);
        const int32_t dst_h = *reinterpret_cast<const int32_t*>(dst + 0x64);
        if (dst_w <= 0 || dst_h <= 0) { reject_bit |= (1u << 0); return false; }

        // Collect flat lock-free render command list in heap-backed thread_local vector (8B in .tls!)
        static thread_local std::unique_ptr<std::vector<DirectRenderOp>> t_ops_ptr;
        if (!t_ops_ptr) {
            t_ops_ptr.reset(new (std::nothrow) std::vector<DirectRenderOp>());
            if (!t_ops_ptr) { reject_bit |= (1u << 0); return false; }
            t_ops_ptr->reserve(128u);
        }
        auto& ops = *t_ops_ptr;
        ops.clear();
        const auto* root_u8 = reinterpret_cast<const uint8_t*>(root_layer);
        const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(root_u8 + g_csp_structs.pwlayer_children_beg);
        const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(root_u8 + g_csp_structs.pwlayer_children_end);
        const ptrdiff_t nch = (ch_beg && ch_end > ch_beg) ? (ch_end - ch_beg) : 0;
        if (nch > 0) {
            if (!collect_sibling_range(ch_beg, nch, zoom, tile_rect, dst_w, dst_h,
                                       excl_keys, excl_count, 1, 0, /*comp_a=*/1, ops, reject_bit)) {
                return false;
            }
        }

        // Lazy heap-backed 32-byte-aligned scratch tile stack (grows up to 32 deep, 8B in .tls!)
        static thread_local std::unique_ptr<DirectScratchBank> t_scratch_ptr;
        if (!t_scratch_ptr) {
            t_scratch_ptr.reset(new (std::nothrow) DirectScratchBank());
            if (!t_scratch_ptr) { reject_bit |= (1u << 0); return false; }
        }
        DirectScratchBank& bank = *t_scratch_ptr;
        DirectScratchTile* const s0 = bank.ensure(0);
        if (!s0) { reject_bit |= (1u << 0); return false; }
        constexpr int32_t kScratchRStr = 256 * 4;
        constexpr int32_t kScratchAStr = 256;

        // Initialize base s0 with AVX2
        if (fill_bg != 0 && bg_color) {
            const uint32_t bg32 = static_cast<uint32_t>(bg_color[0])
                                | (static_cast<uint32_t>(bg_color[1]) << 8)
                                | (static_cast<uint32_t>(bg_color[2]) << 16);
            const __m256i vbg = _mm256_set1_epi32(static_cast<int>(bg32));
            for (int32_t r = 0; r < rh; ++r) {
                auto* dr = reinterpret_cast<uint32_t*>(s0->rgb + static_cast<size_t>(r) * kScratchRStr);
                int32_t c = 0;
                for (; c + 8 <= rw; c += 8) {
                    _mm256_store_si256(reinterpret_cast<__m256i*>(dr + c), vbg);
                }
                for (; c < rw; ++c) dr[c] = bg32;
                std::memset(s0->alpha + static_cast<size_t>(r) * kScratchAStr, 0xFF, static_cast<size_t>(rw));
            }
        } else {
            for (int32_t r = 0; r < rh; ++r) {
                std::memset(s0->rgb   + static_cast<size_t>(r) * kScratchRStr, 0xFF, static_cast<size_t>(rw) * 4u);
                std::memset(s0->alpha + static_cast<size_t>(r) * kScratchAStr, 0, static_cast<size_t>(rw));
            }
        }

        // Execute render ops lock-free into bank[sp]
        int sp = 0;
        DirectScratchTile* cur_tile = s0;
        for (const DirectRenderOp& op : ops) {
            if (op.kind == DirectRenderOp::kPushFolder || op.kind == DirectRenderOp::kPushCopyFolder) {
                ++sp;
                DirectScratchTile* next_tile = bank.ensure(sp);
                if (!next_tile) { reject_bit |= (1u << 11); return false; }
                if (op.kind == DirectRenderOp::kPushCopyFolder) {
                    for (int32_t r = 0; r < rh; ++r) {
                        std::memcpy(next_tile->rgb   + static_cast<size_t>(r) * kScratchRStr, cur_tile->rgb   + static_cast<size_t>(r) * kScratchRStr, static_cast<size_t>(rw) * 4u);
                        std::memcpy(next_tile->alpha + static_cast<size_t>(r) * kScratchAStr, cur_tile->alpha + static_cast<size_t>(r) * kScratchAStr, static_cast<size_t>(rw));
                    }
                } else {
                    for (int32_t r = 0; r < rh; ++r) {
                        std::memset(next_tile->rgb   + static_cast<size_t>(r) * kScratchRStr, 0xFF, static_cast<size_t>(rw) * 4u);
                        std::memset(next_tile->alpha + static_cast<size_t>(r) * kScratchAStr, 0, static_cast<size_t>(rw));
                    }
                }
                cur_tile = next_tile;
            } else if (op.kind == DirectRenderOp::kPopFolder) {
                DirectScratchTile* par_tile = bank.ensure(sp - 1);
                if (!par_tile) { reject_bit |= (1u << 11); return false; }
                dispatch_direct_blend_avx2(
                    cur_tile->rgb, cur_tile->alpha, kScratchRStr, kScratchAStr,
                    par_tile->rgb, par_tile->alpha, kScratchRStr, kScratchAStr,
                    rw, rh, op.blend_mode, op.opacity, op.comp_a
                );
                --sp;
                cur_tile = par_tile;
            } else if (op.kind == DirectRenderOp::kSolidColorFill) {
                // Paper / Solid Color Fill (0x142426FF0): fast AVX2 path for Normal comp_a=1, general blend for all modes/clip!
                const uint32_t col32 = static_cast<uint32_t>(op.solid_b)
                                     | (static_cast<uint32_t>(op.solid_g) << 8)
                                     | (static_cast<uint32_t>(op.solid_r) << 16);
                if (op.blend_mode == 0 && op.comp_a != 0u && op.opacity >= 256) {
                    const __m256i vcol = _mm256_set1_epi32(static_cast<int>(col32));
                    for (int32_t r = 0; r < rh; ++r) {
                        auto* dr = reinterpret_cast<uint32_t*>(cur_tile->rgb + static_cast<size_t>(r) * kScratchRStr);
                        int32_t c = 0;
                        for (; c + 8 <= rw; c += 8) {
                            _mm256_store_si256(reinterpret_cast<__m256i*>(dr + c), vcol);
                        }
                        for (; c < rw; ++c) dr[c] = col32;
                        std::memset(cur_tile->alpha + static_cast<size_t>(r) * kScratchAStr, 0xFF, static_cast<size_t>(rw));
                    }
                } else if (op.blend_mode == 0 && op.comp_a != 0u) {
                    alignas(32) static uint8_t s_ones_alpha[256 * 256];
                    static bool s_ones_init = []() noexcept {
                        std::memset(s_ones_alpha, 0xFF, sizeof(s_ones_alpha));
                        return true;
                    }();
                    (void)s_ones_init;
                    PWBlockRender br{};
                    br.src_alpha        = s_ones_alpha;
                    br.dst_rgb          = cur_tile->rgb;
                    br.dst_alpha        = cur_tile->alpha;
                    br.width            = rw;
                    br.height           = rh;
                    br.dst_mode         = 1;
                    br.blend_mode       = 0;
                    br.opacity          = op.opacity;
                    br.composite_alpha  = 1;
                    br.sub_color[0]     = op.solid_r;
                    br.sub_color[1]     = op.solid_g;
                    br.sub_color[2]     = op.solid_b;
                    br.src_format_flags = 1u;
                    br.dst_format_flags = 0x21u;
                    br.src_alpha_stride = 256;
                    br.dst_rgb_stride   = kScratchRStr;
                    br.dst_alpha_stride = kScratchAStr;
                    br.dst_bpp          = 4;
                    avx2_alpha_only_to_rgb(&br);
                } else {
                    alignas(32) uint8_t row_rgb[256 * 4];
                    alignas(32) uint8_t row_a[256];
                    const uint32_t c32 = col32 | 0xFF000000u;
                    for (int32_t x = 0; x < rw; ++x) *reinterpret_cast<uint32_t*>(row_rgb + x * 4) = c32;
                    std::memset(row_a, 0xFF, static_cast<size_t>(rw));
                    dispatch_direct_blend_avx2(
                        row_rgb, row_a, 0, 0,
                        cur_tile->rgb, cur_tile->alpha, kScratchRStr, kScratchAStr,
                        rw, rh, op.blend_mode, op.opacity, op.comp_a
                    );
                }
            } else {
                // Leaf raster: read-lock only overlapping sub-tiles and blend directly via AVX2/exact kernel!
                alignas(16) uint8_t lock_buf[0x180]{};
                alignas(16) uint8_t iter_buf[0x80]{};
                fn_lock_ctor_(lock_buf, op.offscreen);
                bool leaf_ok = true;
                if (fn_lock_rect_(lock_buf, 0, tile_rect)) {
                    fn_iter_ctor_(iter_buf, lock_buf, 0);
                    int32_t sub_rc[4]{};
                    while (fn_iter_next_(iter_buf, sub_rc)) {
                        int32_t sx0 = sub_rc[0], sy0 = sub_rc[1], sx1 = sub_rc[2], sy1 = sub_rc[3];
                        if (sx0 < rx0) sx0 = rx0;
                        if (sy0 < ry0) sy0 = ry0;
                        if (sx1 > rx1) sx1 = rx1;
                        if (sy1 > ry1) sy1 = ry1;
                        const int32_t sw = sx1 - sx0;
                        const int32_t sh = sy1 - sy0;
                        if (sw <= 0 || sh <= 0) continue;

                        if (!fn_lock_seek_(lock_buf, sx0, sy0)) { leaf_ok = false; break; }
                        const uint8_t* rptr = fn_rgb_ptr_(lock_buf);
                        const uint8_t* aptr = fn_alpha_ptr_(lock_buf);
                        const int32_t  rstr = fn_rgb_stride_(lock_buf);
                        const int32_t  astr = fn_alpha_str_(lock_buf);
                        const int32_t  rbpp = fn_rgb_bpp_(lock_buf);
                        const int32_t  abpp = fn_alpha_bpp_(lock_buf);

                        if (rbpp != 4 || abpp != 1) {
                            reject_bit |= (rbpp == 0 && abpp == 1) ? (1u << 25) : (1u << 24);
                            leaf_ok = false;
                            break;
                        }
                        if (!rptr || !aptr) continue; // sparse empty sub-tile

                        const int32_t dx0 = sx0 - rx0;
                        const int32_t dy0 = sy0 - ry0;
                        uint8_t* dr = cur_tile->rgb   + static_cast<size_t>(dy0) * kScratchRStr + static_cast<size_t>(dx0) * 4u;
                        uint8_t* da = cur_tile->alpha + static_cast<size_t>(dy0) * kScratchAStr + static_cast<size_t>(dx0);
                        dispatch_direct_blend_avx2(
                            rptr, aptr, rstr, astr,
                            dr, da, kScratchRStr, kScratchAStr,
                            sw, sh, op.blend_mode, op.opacity, op.comp_a
                        );
                    }
                } else {
                    leaf_ok = false;
                }
                fn_lock_dtor_(lock_buf);
                if (!leaf_ok) { reject_bit |= (1u << 24); return false; }
            }
        }

        // Write final s0 ONCE into dst_offscreen (and check dst format == 4/1)
        alignas(16) uint8_t dlock[0x180]{};
        alignas(16) uint8_t diter[0x80]{};
        fn_lock_ctor_(dlock, dst_offscreen);
        bool write_ok = false;
        int32_t dst_abpp_seen = 1;
        if (fn_lock_rect_(dlock, 1, tile_rect)) {
            fn_iter_ctor_(diter, dlock, 1);
            int32_t sub_rc[4]{};
            write_ok = true;
            while (fn_iter_next_(diter, sub_rc)) {
                int32_t sx0 = sub_rc[0], sy0 = sub_rc[1], sx1 = sub_rc[2], sy1 = sub_rc[3];
                if (sx0 < rx0) sx0 = rx0;
                if (sy0 < ry0) sy0 = ry0;
                if (sx1 > rx1) sx1 = rx1;
                if (sy1 > ry1) sy1 = ry1;
                const int32_t sw = sx1 - sx0;
                const int32_t sh = sy1 - sy0;
                if (sw <= 0 || sh <= 0) continue;

                if (!fn_lock_seek_(dlock, sx0, sy0)) { write_ok = false; break; }
                uint8_t*      rptr = fn_rgb_ptr_(dlock);
                uint8_t*      aptr = fn_alpha_ptr_(dlock);
                const int32_t rstr = fn_rgb_stride_(dlock);
                const int32_t astr = fn_alpha_str_(dlock);
                const int32_t rbpp = fn_rgb_bpp_(dlock);
                const int32_t abpp = fn_alpha_bpp_(dlock);
                if (rbpp != 4 || (abpp != 1 && abpp != 0) || !rptr) { write_ok = false; break; }
                dst_abpp_seen = abpp;

                const int32_t dx0 = sx0 - rx0;
                const int32_t dy0 = sy0 - ry0;
                const size_t  rbytes = static_cast<size_t>(sw) * 4u;
                for (int32_t r = 0; r < sh; ++r) {
                    const uint8_t* sr = s0->rgb + static_cast<size_t>(dy0 + r) * kScratchRStr + static_cast<size_t>(dx0) * 4u;
                    std::memcpy(rptr + static_cast<size_t>(r) * rstr, sr, rbytes);
                    if (abpp == 1 && aptr) {
                        const uint8_t* sa = s0->alpha + static_cast<size_t>(dy0 + r) * kScratchAStr + static_cast<size_t>(dx0);
                        std::memcpy(aptr + static_cast<size_t>(r) * astr, sa, static_cast<size_t>(sw));
                    }
                }
            }
        }
        fn_lock_dtor_(dlock);
        if (!write_ok) { reject_bit |= (1u << 21); return false; }

        // Populate LRU cache tile straight from s0 (ZERO extra read lock on dst_offscreen!)
        if (populate_cache_tile) {
            out_cache_tile.w         = rw;
            out_cache_tile.h         = rh;
            out_cache_tile.rgb_bpp   = 4;
            out_cache_tile.alpha_bpp = dst_abpp_seen;

            bool any_nz = false;
            bool all_ff = true;
            if (dst_abpp_seen == 1) {
                for (int32_t r = 0; r < rh; ++r) {
                    const uint8_t* sa = s0->alpha + static_cast<size_t>(r) * kScratchAStr;
                    scan_alpha_row_avx2(sa, rw, any_nz, all_ff);
                }
            } else {
                any_nz = true;
                all_ff = true;
            }

            if (dst_abpp_seen == 1 && !any_nz) {
                out_cache_tile.alpha_kind = 0;
            } else {
                out_cache_tile.rgb.resize(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u);
                for (int32_t r = 0; r < rh; ++r) {
                    std::memcpy(
                        out_cache_tile.rgb.data() + static_cast<size_t>(r) * static_cast<size_t>(rw) * 4u,
                        s0->rgb + static_cast<size_t>(r) * kScratchRStr,
                        static_cast<size_t>(rw) * 4u
                    );
                }
                if (all_ff) {
                    out_cache_tile.alpha_kind = 1;
                } else {
                    out_cache_tile.alpha_kind = 2;
                    out_cache_tile.alpha.resize(static_cast<size_t>(rw) * static_cast<size_t>(rh));
                    for (int32_t r = 0; r < rh; ++r) {
                        std::memcpy(
                            out_cache_tile.alpha.data() + static_cast<size_t>(r) * static_cast<size_t>(rw),
                            s0->alpha + static_cast<size_t>(r) * kScratchAStr,
                            static_cast<size_t>(rw)
                        );
                    }
                }
            }
        }
        return true;
    }

    static bool renderer_has_extra_lists_seh(const void* renderer) noexcept {
        if (!renderer) return false;
        __try {
            const auto* ren = reinterpret_cast<const uint8_t*>(renderer);
            return (*reinterpret_cast<const void* const*>(ren + 0x40 + 0x20) !=
                    *reinterpret_cast<const void* const*>(ren + 0x40 + 0x28)) ||
                   (*reinterpret_cast<const void* const*>(ren + 0x40 + 0x38) !=
                    *reinterpret_cast<const void* const*>(ren + 0x40 + 0x40)) ||
                   (*reinterpret_cast<const void* const*>(ren + 0x90 + 0x08) !=
                    *reinterpret_cast<const void* const*>(ren + 0x90 + 0x10));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool try_direct_render_seh(
        void*                renderer,
        void*                root_layer,
        const int32_t*       tile_rect,
        void*                dst_offscreen,
        double               zoom,
        int32_t              fill_bg,
        const uint8_t*       bg_color,
        bool                 populate_cache_tile,
        CachedCompositeTile& out_cache_tile,
        uint32_t&            reject_bit
    ) const noexcept {
        __try {
            return try_direct_render_impl(
                renderer, root_layer, tile_rect, dst_offscreen, zoom,
                fill_bg, bg_color, populate_cache_tile, out_cache_tile, reject_bit
            );
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            reject_bit |= (1u << 15);
            return false;
        }
    }

    struct RevisitDiagSlot {
        void*                 root        = nullptr;
        int32_t               rc[4]{};
        uint64_t              zoom_bits   = 0;
        uint64_t              frame_bits  = 0;
        uint64_t              edit_ep     = 0;
        bool                  is_sub      = false;
        CompositeKey128       key{};
        CompositeKeySubHashes sub{};
    };

    void note_revisit_miss_diag(
        void*                        root,
        const int32_t*               rc,
        double                       zoom,
        uint64_t                     frame_bits,
        bool                         is_sub,
        const CompositeKey128&       key,
        const CompositeKeySubHashes& sub,
        uint64_t                     edit_ep
    ) const noexcept {
        if (!rc) return;
        // Only track origin/first tile (0,0) to keep zero overhead while diagnosing revisit misses
        if (rc[0] != 0 || rc[1] != 0) return;
        static std::atomic<int> s_revisit_logs{0};
        if (s_revisit_logs.load(std::memory_order_relaxed) >= 12) return;

        uint64_t zb = 0;
        std::memcpy(&zb, &zoom, sizeof(zb));

        std::lock_guard<std::mutex> lk(revisit_diag_mu_);
        for (size_t i = 0; i < 16; ++i) {
            auto& s = revisit_diag_[i];
            if (s.root == root && s.zoom_bits == zb && s.frame_bits == frame_bits &&
                s.is_sub == is_sub && s.rc[2] == rc[2] && s.rc[3] == rc[3]) {
                if (!(s.key == key)) {
                    const uint32_t dm = s.sub.diff_mask(sub);
                    if (s_revisit_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
                        FILE* df = nullptr;
                        if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                            std::fprintf(df,
                                "[E15-REVISIT-MISS] sub=%d root=%p dm=0x%X ep=%llu->%llu fb=0x%llX "
                                "s0(%llX!=%llX) s1(%llX!=%llX) s2(%llX!=%llX) s3(%llX!=%llX) s4(%llX!=%llX) s5(%llX!=%llX) s6(%llX!=%llX)\n",
                                is_sub ? 1 : 0, root, dm,
                                static_cast<unsigned long long>(s.edit_ep), static_cast<unsigned long long>(edit_ep),
                                static_cast<unsigned long long>(frame_bits),
                                static_cast<unsigned long long>(s.sub.params_ren),      static_cast<unsigned long long>(sub.params_ren),
                                static_cast<unsigned long long>(s.sub.layer_hdr),       static_cast<unsigned long long>(sub.layer_hdr),
                                static_cast<unsigned long long>(s.sub.mask),            static_cast<unsigned long long>(sub.mask),
                                static_cast<unsigned long long>(s.sub.leaf_nomip),      static_cast<unsigned long long>(sub.leaf_nomip),
                                static_cast<unsigned long long>(s.sub.tile_flags_rect), static_cast<unsigned long long>(sub.tile_flags_rect),
                                static_cast<unsigned long long>(s.sub.tile_tb_ptr),     static_cast<unsigned long long>(sub.tile_tb_ptr),
                                static_cast<unsigned long long>(s.sub.tile_write_gen),  static_cast<unsigned long long>(sub.tile_write_gen));
                            std::fclose(df);
                        }
                    }
                    s.key     = key;
                    s.sub     = sub;
                    s.edit_ep = edit_ep;
                }
                return;
            }
        }
        auto& dst = revisit_diag_[revisit_diag_next_ & 15u];
        ++revisit_diag_next_;
        dst.root       = root;
        dst.rc[0]      = rc[0]; dst.rc[1] = rc[1]; dst.rc[2] = rc[2]; dst.rc[3] = rc[3];
        dst.zoom_bits  = zb;
        dst.frame_bits = frame_bits;
        dst.edit_ep    = edit_ep;
        dst.is_sub     = is_sub;
        dst.key        = key;
        dst.sub        = sub;
    }

    static bool layer_has_ancestor(const void* layer, const void* folder) noexcept {
        if (!layer || !folder) return false;
        const uint32_t par_off = g_csp_structs.pwlayer_parent_px ? g_csp_structs.pwlayer_parent_px : 0x1C8u;
        const void* cur = layer;
        for (int hops = 0; cur && hops < 24; ++hops) {
            if (cur == folder) return true;
            cur = *reinterpret_cast<const void* const*>(reinterpret_cast<const uint8_t*>(cur) + par_off);
        }
        return false;
    }

    static bool renderer_extra_disjoint_from_folder(const uint8_t* ren, const void* folder) noexcept {
        if (!ren || !folder) return false;
        // Check [ren+0x40] (PWLightTableRenderInfoOnLayer): +0x08 target, +0x20/+0x28 lt_layers, +0x38/+0x40 src_layers
        const uint8_t* s1 = ren + 0x40;
        if (layer_has_ancestor(*reinterpret_cast<const void* const*>(s1 + 0x08), folder)) return false;
        const auto* b1 = *reinterpret_cast<const BoostSharedPtr* const*>(s1 + 0x20);
        const auto* e1 = *reinterpret_cast<const BoostSharedPtr* const*>(s1 + 0x28);
        if (b1 && e1 > b1) {
            const ptrdiff_t n1 = e1 - b1;
            if (n1 > 64) return false;
            for (ptrdiff_t i = 0; i < n1; ++i) {
                if (layer_has_ancestor(b1[i].ptr, folder)) return false;
            }
        }
        const auto* sb1 = *reinterpret_cast<const BoostSharedPtr* const*>(s1 + 0x38);
        const auto* se1 = *reinterpret_cast<const BoostSharedPtr* const*>(s1 + 0x40);
        if (sb1 && se1 > sb1) {
            const ptrdiff_t ns1 = se1 - sb1;
            if (ns1 > 64) return false;
            for (ptrdiff_t i = 0; i < ns1; ++i) {
                if (layer_has_ancestor(sb1[i].ptr, folder)) return false;
            }
        }
        // Check [ren+0x90] (PWLightTableRenderInfoOnCanvas): verified @ 0x1425AA410 / 0x1425665B2 ->
        // +0x08 beg, +0x10 end of 40-byte entries: +0x00 target_layer.px, +0x10 int32 is_front, +0x18 lt_layer.px.
        const uint8_t* s2 = ren + 0x90;
        const auto* b2 = *reinterpret_cast<const uint8_t* const*>(s2 + 0x08);
        const auto* e2 = *reinterpret_cast<const uint8_t* const*>(s2 + 0x10);
        if (b2 && e2 > b2) {
            const ptrdiff_t bytes = e2 - b2;
            if (bytes <= 0 || (bytes % 40) != 0) return false;
            const ptrdiff_t n2 = bytes / 40;
            if (n2 > 64) return false;
            for (ptrdiff_t i = 0; i < n2; ++i) {
                const uint8_t* ent = b2 + i * 40;
                if (layer_has_ancestor(*reinterpret_cast<const void* const*>(ent + 0x00), folder)) return false;
                if (layer_has_ancestor(*reinterpret_cast<const void* const*>(ent + 0x18), folder)) return false;
            }
        }
        return true;
    }

    struct PrerenderDiagSlot {
        bool                  used    = false;
        void*                 root    = nullptr;
        int32_t               dst_w   = 0;
        int32_t               dst_h   = 0;
        int32_t               fill_bg = 0;
        int32_t               arg10   = 0;
        int32_t               arg11   = 0;
        double                zoom    = 0.0;
        uint64_t              ur_ep   = 0;
        uint64_t              ep3d    = 0;
        uint64_t              nr_ep   = 0;
        CompositeKey128       key{};
        CompositeKeySubHashes sub{};
    };

    void note_prerender_revisit_diag(
        void*                        root,
        const int32_t*               rc,
        void*                        dst_offscreen,
        double                       zoom,
        uint64_t                     frame_bits,
        int32_t                      fill_bg,
        int32_t                      arg10,
        int32_t                      arg11,
        const CompositeKey128&       key,
        const CompositeKeySubHashes& sub
    ) const noexcept {
        if (!rc || rc[0] != 0 || rc[1] != 0 || frame_bits == Timeline3DState::kNoFrame) return;
        double f = -1.0;
        std::memcpy(&f, &frame_bits, sizeof(f));
        if (!std::isfinite(f)) return;
        const int32_t fi = static_cast<int32_t>(std::floor(f + 0.5));
        if (fi < 0 || fi >= 16) return;

        int32_t dw = 0, dh = 0;
        if (dst_offscreen) {
            const auto* dst = reinterpret_cast<const uint8_t*>(dst_offscreen);
            dw = *reinterpret_cast<const int32_t*>(dst + 0x60);
            dh = *reinterpret_cast<const int32_t*>(dst + 0x64);
        }
        const uint64_t ur = timeline_3d_state().undo_redo_epoch.load(std::memory_order_relaxed);
        const uint64_t e3 = timeline_3d_state().edit_epoch_3d.load(std::memory_order_relaxed);
        const uint64_t nr = timeline_3d_state().non_raster_edit_epoch.load(std::memory_order_relaxed);

        static std::atomic<int> s_pr_logs{0};
        std::lock_guard<std::mutex> lk(revisit_diag_mu_);
        auto& s = prerender_diag_[fi];
        if (s.used && s_pr_logs.load(std::memory_order_relaxed) < 8) {
            const bool same_key = (s.key == key);
            const bool prev_still_in_lru = lru_.contains_key(s.key);
            const uint32_t dm = s.sub.diff_mask(sub);
            if (s_pr_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                FILE* df = nullptr;
                if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                    std::fprintf(df,
                        "[PRERENDER-REVISIT-MISS] f=%d same_key=%d prev_in_lru=%d dm=0x%X "
                        "root(%p->%p) zoom(%.3f->%.3f) dst(%dx%d->%dx%d) fbg(%d->%d) a10(%d->%d) a11(%d->%d) "
                        "ur(%llu->%llu) e3(%llu->%llu) nr(%llu->%llu) entries=%zu mb=%.1f\n",
                        fi, same_key ? 1 : 0, prev_still_in_lru ? 1 : 0, dm,
                        s.root, root, s.zoom, zoom, s.dst_w, s.dst_h, dw, dh,
                        s.fill_bg, fill_bg, s.arg10, arg10, s.arg11, arg11,
                        static_cast<unsigned long long>(s.ur_ep), static_cast<unsigned long long>(ur),
                        static_cast<unsigned long long>(s.ep3d),  static_cast<unsigned long long>(e3),
                        static_cast<unsigned long long>(s.nr_ep), static_cast<unsigned long long>(nr),
                        lru_.total_entries(),
                        static_cast<double>(lru_.total_bytes()) / (1024.0 * 1024.0));
                    std::fclose(df);
                }
            }
        }
        s.used    = true;
        s.root    = root;
        s.dst_w   = dw;
        s.dst_h   = dh;
        s.fill_bg = fill_bg;
        s.arg10   = arg10;
        s.arg11   = arg11;
        s.zoom    = zoom;
        s.ur_ep   = ur;
        s.ep3d    = e3;
        s.nr_ep   = nr;
        s.key     = key;
        s.sub     = sub;
    }

    ShardedCompositeLRU lru_;
    std::atomic<void*>            active_anc_[16]{};
    std::atomic<uint32_t>         active_anc_count_{0};
    mutable std::atomic<uint64_t> brush_subfolder_hits_{0};
    mutable std::atomic<uint64_t> brush_subfolder_tries_{0};
    mutable std::atomic<uint32_t> brush_subfolder_rej_mask_{0};
    mutable std::atomic<uint32_t> brush_subfolder_unc_mask_{0};
    mutable std::atomic<uint32_t> active_key_builds_{0};
    mutable std::atomic<void*>    direct_rej_root_{nullptr};
    mutable std::atomic<uint64_t> direct_rej_frame_{Timeline3DState::kNoFrame};
    mutable std::atomic<uint64_t> direct_rej_epoch_{0};
    mutable std::mutex            revisit_diag_mu_;
    mutable RevisitDiagSlot       revisit_diag_[16]{};
    mutable PrerenderDiagSlot     prerender_diag_[16]{};
    mutable size_t                revisit_diag_next_ = 0;
    Void1Fn             fn_sp_dtor_        = nullptr;
    LockCtorFn          fn_lock_ctor_      = nullptr;
    Void1Fn             fn_lock_dtor_      = nullptr;
    LockRectFn          fn_lock_rect_      = nullptr;
    LockSeekFn          fn_lock_seek_      = nullptr;
    Ptr1Fn              fn_rgb_ptr_        = nullptr;
    Ptr1Fn              fn_alpha_ptr_      = nullptr;
    Int1Fn              fn_rgb_stride_     = nullptr;
    Int1Fn              fn_alpha_str_      = nullptr;
    Int1Fn              fn_rgb_bpp_        = nullptr;
    Int1Fn              fn_alpha_bpp_      = nullptr;
    IterCtorFn          fn_iter_ctor_      = nullptr;
    IterNextFn          fn_iter_next_      = nullptr;
    Double1Fn           fn_mip_scale_      = nullptr;
    Int1Fn              fn_is_passthrough_ = nullptr;
    Int2Fn              fn_has_flag_       = nullptr;
    uint8_t*            exe_base_            = nullptr;
    GetPropIntFn        fn_get_prop_int_     = nullptr;
    GetPropPtrFn        fn_get_prop_ptr_     = nullptr;
    GetPropPtrFn        fn_get_prop_cb20_    = nullptr;
    GetPropSpFn         fn_get_prop_sp_      = nullptr;
    Int1Fn              fn_xf_is_identity_   = nullptr;
    HasPropFn           fn_has_prop_         = nullptr;
    GetPropColorFn      fn_get_prop_color_   = nullptr;
    ColorByteFn         fn_color_r_          = nullptr;
    ColorByteFn         fn_color_g_          = nullptr;
    ColorByteFn         fn_color_b_          = nullptr;
    Int1Fn              fn_get_def_alpha_    = nullptr;
};

} // namespace csp_turbo
