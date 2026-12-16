#pragma once

#include "csp_symbol_table.hpp"
#include "ui_turbo_engines.hpp" // BoostSharedPtr
#include "crash_shield.hpp"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Experimental (General): Dim the Layer palette eye icon on layers with no canvas data.
//
// Verified CSP 5.2.1.0 ABI (CLIPStudioPaint.exe SHA-256 7bc7853a..., read-only disassembly):
//   - URLayerListView vtable @ RVA 0x4B96630; slot 45 = URLayerListView::Draw @ RVA 0xAD6200
//       void __fastcall(void* view, void* gc)   (same Draw slot as PWTimeLineLayoutView::Draw)
//   - [view + 0x288 .. +0x290)  = std::vector<URLayerListViewItem> (stride 0x210)
//   - Draw's eye column (0xAD6C80..0xAD6CCD) draws the eye image (global 0x5E24398) at
//     [item + 0x10] through the icon helper 0xAD7720(view, gc, rect, image, tint*, dark_flag):
//       state = [item + 0x1C0]
//       if ([item + 0x1D4] & 0x400): state & 0x11 -> tint 0x80808080 (else no eye)
//       else: state & 0x10 -> tint 0xFFFFFFFF (full), state & 0x01 -> tint 0x80808080 (dim),
//             other non-zero -> tint 0x40404040, 0 -> no eye (small placeholder only).
//   - URLayerOrderController::MakeLayerListInfo (0xAF4F20) computes the eye state:
//       own-hidden -> 0, effectively visible -> 0x11, visible but parent hidden -> 0x01.
//     So CSP already has a native "dimmed eye": state 0x01. During URLayerListView::Draw we
//     transiently map 0x11 -> 0x01 for empty layers and restore it right after, so the dim
//     look is CSP's own (same tint, same dark/light icon variant, same DPI scaling).
//     [item + 0x1C0] is read nowhere else in Draw / DrawItem (0xAD8010).
//   - [item + 0x1F0] = weak_ptr element copied from info+0x138, which MakeLayerListInfo fills via
//     0xCA94C0(layer) -> shared_ptr at [PWLayer + 0xE8]. That per-layer sub-object identifies
//     the item's PWLayer without relying on row order.
//   - PWLayer: [+0x168] flags (bit 0x10 = procedural Paper/Fill/Gradient/Tone/Correction),
//     [+0x1C4] folder flags (bit 0 = folder), [+0xB8] PWOffscreenMipmap (level-0 pixels).
//   - PWOffscreen: [+0x90/+0x94] tiles_x/y, [+0x9C] alpha bpp, [+0xC0/+0xC4] tile w/h,
//     [+0xD8] default fill alpha, [+0x100..+0x108) TileEntry[] (stride 0x48).
//   - TileEntry: [+0x30] per-tile revision, [+0x38] TileBlock* (null = default fill);
//     TileEntry::LockRead/UnlockRead return the tile's alpha plane (256x256) first.
// ============================================================================

namespace empty_eye_abi {
inline constexpr uint32_t kViewItemsBeg      = 0x288u;
inline constexpr uint32_t kViewItemsEnd      = 0x290u;
inline constexpr uint32_t kItemStride        = 0x210u;
inline constexpr uint32_t kItemEyeState      = 0x1C0u;
inline constexpr uint32_t kItemRowFlags      = 0x1D4u;
inline constexpr uint32_t kItemLayerKey      = 0x1F0u;
inline constexpr uint32_t kLayerItemKey      = 0xE8u;
inline constexpr uint32_t kLayerFlags        = 0x168u;
inline constexpr uint32_t kLayerMipmap       = 0xB8u;
inline constexpr uint32_t kLayerOff88        = 0x88u;
inline constexpr uint32_t kEyeVisible        = 0x10u;  // effectively visible -> full-strength eye
inline constexpr uint32_t kEyeOwnVisible     = 0x01u;  // visible, parent hidden -> CSP's dimmed eye
inline constexpr uint32_t kRowUniformTint    = 0x400u; // row draws every visible eye at 0x80 already
inline constexpr size_t   kMaxItems          = 8192u;
inline constexpr size_t   kTileEntryStride   = 0x48u;
inline constexpr int32_t  kMaxFolderDepth    = 64;
} // namespace empty_eye_abi

// Pure: the eye state CSP should see for an item whose layer holds no canvas data.
// Only a full-strength eye (state & 0x10) on a normal row is dimmed; hidden layers (0), already-dim
// eyes (parent hidden) and uniform-tint rows are returned unchanged.
inline uint32_t dim_eye_state_for_empty(uint32_t state, uint32_t row_flags) noexcept {
    if ((row_flags & empty_eye_abi::kRowUniformTint) != 0u) return state;
    if ((state & empty_eye_abi::kEyeVisible) == 0u) return state;
    return (state & ~empty_eye_abi::kEyeVisible) | empty_eye_abi::kEyeOwnVisible;
}

// Pure mirror of URLayerListView::Draw's eye tint selection (0xAD6C80). 0 = no eye icon drawn.
inline uint8_t native_eye_tint(uint32_t state, uint32_t row_flags) noexcept {
    if ((row_flags & empty_eye_abi::kRowUniformTint) != 0u) return (state & 0x11u) ? 0x80u : 0u;
    if ((state & 0x10u) != 0u) return 0xFFu;
    if ((state & 0x01u) != 0u) return 0x80u;
    return (state != 0u) ? 0x40u : 0u;
}

// Pure model of CSP's modulated icon draw: each channel lerps from the row background toward the
// icon colour by tint/255 (the 0xAD7720 tint is a per-channel gray modulation). BGRA in, BGRA out;
// the destination alpha (row background) is preserved.
inline uint32_t blend_tinted_icon_px(uint32_t icon_bgra, uint32_t bg_bgra, uint8_t tint) noexcept {
    const uint32_t ia = (icon_bgra >> 24) & 0xFFu;
    const uint32_t k  = (ia * tint + 127u) / 255u; // effective coverage 0..255
    uint32_t out = bg_bgra & 0xFF000000u;
    for (uint32_t sh = 0u; sh < 24u; sh += 8u) {
        const int32_t ic = static_cast<int32_t>((icon_bgra >> sh) & 0xFFu);
        const int32_t bc = static_cast<int32_t>((bg_bgra >> sh) & 0xFFu);
        const int32_t v  = bc + ((ic - bc) * static_cast<int32_t>(k) + (ic >= bc ? 127 : -127)) / 255;
        out |= static_cast<uint32_t>(std::clamp(v, 0, 255)) << sh;
    }
    return out;
}

inline int32_t bgra_luma(uint32_t bgra) noexcept {
    const int32_t b = static_cast<int32_t>(bgra & 0xFFu);
    const int32_t g = static_cast<int32_t>((bgra >> 8) & 0xFFu);
    const int32_t r = static_cast<int32_t>((bgra >> 16) & 0xFFu);
    return (r * 299 + g * 587 + b * 114 + 500) / 1000;
}

// Fast OR-reduction over an alpha plane: true iff any byte is non-zero.
inline bool alpha_plane_any_nonzero(const uint8_t* p, size_t len) noexcept {
    size_t i = 0u;
    for (; i + 128u <= len; i += 128u) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 32u));
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 64u));
        const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 96u));
        const __m256i o = _mm256_or_si256(_mm256_or_si256(a, b), _mm256_or_si256(c, d));
        if (!_mm256_testz_si256(o, o)) return true;
    }
    uint64_t acc = 0u;
    for (; i + 8u <= len; i += 8u) {
        uint64_t w = 0u;
        std::memcpy(&w, p + i, 8u);
        acc |= w;
    }
    for (; i < len; ++i) acc |= p[i];
    return acc != 0u;
}

struct EmptyLayerEyeStats {
    uint64_t draw_calls      = 0u; // URLayerListView::Draw passes seen while enabled
    uint64_t items_seen      = 0u; // items with a full-strength eye evaluated
    uint64_t dimmed          = 0u; // eyes drawn dimmed (empty layers)
    uint64_t non_empty       = 0u; // eyes left at full strength
    uint64_t unmapped        = 0u; // items whose layer could not be resolved (left stock)
    uint64_t cache_hits      = 0u; // layer verdicts served from the epoch cache
    uint64_t tile_scans      = 0u; // allocated tiles alpha-scanned (cold)
    uint64_t tile_memo_hits  = 0u; // allocated tiles served from the (te, block, revision) memo
    uint64_t deferred        = 0u; // layers left non-empty because the per-pass budget ran out
    uint64_t flips           = 0u; // empty <-> non-empty transitions observed
    uint64_t invalidates     = 0u; // Layer palette repaints requested
    uint64_t faults          = 0u; // SEH faults while reading CSP memory (treated as non-empty)
    uint64_t last_pass_us    = 0u; // duration of the last evaluation pass
    uint64_t max_pass_us     = 0u;
};

class EmptyLayerEyeEngine {
public:
    enum class Verdict : uint8_t { HasData = 0, Empty = 1, Deferred = 2 };

    using TeLockReadFn   = uint8_t*(__fastcall*)(void* tile_entry);
    using TeUnlockReadFn = void(__fastcall*)(void* tile_entry);
    using HasPropFn      = uint8_t(__fastcall*)(void* layer, int32_t prop_id);
    using GetPropPtrFn   = int32_t(__fastcall*)(void* layer, int32_t prop_id, void** out);

    struct Bindings {
        TeLockReadFn   te_lock_read     = nullptr;
        TeUnlockReadFn te_unlock_read   = nullptr;
        HasPropFn      has_prop         = nullptr;
        GetPropPtrFn   get_prop_ptr     = nullptr;
        uint32_t       off_folder_flags = 0x1C4u;
        uint32_t       off_children_beg = 0x1E8u;
        uint32_t       off_children_end = 0x1F0u;
    };

    // Per-paint budget: bounded cold work so a 500-layer document never hitches the palette.
    struct PassBudget {
        uint32_t max_cold_tiles = 64u;
        uint32_t cold_used      = 0u;
        uint64_t deadline_qpc   = 0u; // 0 = no time limit
        bool     exhausted      = false;
        bool take_cold_tile() noexcept {
            if (exhausted) return false;
            if (cold_used >= max_cold_tiles) { exhausted = true; return false; }
            if (deadline_qpc != 0u) {
                LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
                if (static_cast<uint64_t>(q.QuadPart) >= deadline_qpc) { exhausted = true; return false; }
            }
            ++cold_used;
            return true;
        }
    };

    static PassBudget make_budget(uint32_t max_cold_tiles, double max_ms) noexcept {
        PassBudget b{};
        b.max_cold_tiles = max_cold_tiles;
        if (max_ms > 0.0) {
            LARGE_INTEGER f{}, q{};
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&q);
            b.deadline_qpc = static_cast<uint64_t>(q.QuadPart) +
                             static_cast<uint64_t>(static_cast<double>(f.QuadPart) * max_ms / 1000.0);
        }
        return b;
    }

    EmptyLayerEyeEngine() : layer_cache_(kLayerCacheSize), tile_memo_(kTileMemoSize) {
        for (size_t i = 0u; i < kTileMemoSize; ++i) {
            unlock_gen_[i].store(0u, std::memory_order_relaxed);
        }
    }

    void bind(const Bindings& b) noexcept { bind_ = b; }
    const Bindings& bindings() const noexcept { return bind_; }

    void clear_caches() noexcept {
        std::fill(layer_cache_.begin(), layer_cache_.end(), LayerSlot{});
        std::fill(tile_memo_.begin(), tile_memo_.end(), TileSlot{});
    }

    // Lock-free per-tile UnlockWrite generation (Issue #102): called from TileEntry::UnlockWrite
    // BEFORE releasing [te+0x28], so in-place erases/clears and TileEntry::MoveFrom ABA never hit
    // a stale tile_memo_ entry even when [te+0x30] did not advance.
    void on_tile_unlock_write(const void* te) noexcept {
        if (!te) return;
        unlock_gen_[tile_slot(static_cast<const uint8_t*>(te))].fetch_add(1u, std::memory_order_release);
    }

    uint32_t tile_unlock_gen(const void* te) const noexcept {
        if (!te) return 0u;
        return unlock_gen_[tile_slot(static_cast<const uint8_t*>(te))].load(std::memory_order_acquire);
    }

    // Classify one PWLayer. `epoch` must change whenever canvas content may have changed
    // (CSP-Turbo passes g_canvas_content_gen ^ g_gpu_scene_gen mixed); identical epochs reuse the
    // cached verdict. Never mutates CSP state; faults read as HasData.
    Verdict evaluate(const uint8_t* layer, uint64_t epoch, PassBudget& budget) noexcept {
        const uint8_t* chain[empty_eye_abi::kMaxFolderDepth + 1]{};
        return eval_rec(layer, epoch, budget, 0, chain);
    }

    // Result of the last completed (non-deferred) evaluation of `layer`, for flip detection.
    // Returns false if unknown.
    bool last_known_empty(const uint8_t* layer, bool& out_empty) const noexcept {
        const LayerSlot& s = layer_cache_[layer_slot(layer)];
        if (s.layer != layer || !s.valid) return false;
        out_empty = s.empty;
        return true;
    }

    EmptyLayerEyeStats& stats() noexcept { return stats_; }
    const EmptyLayerEyeStats& stats() const noexcept { return stats_; }

private:
    static constexpr size_t kLayerCacheSize = 4096u; // power of two
    static constexpr size_t kTileMemoSize   = 4096u; // power of two

    struct LayerSlot {
        const uint8_t* layer = nullptr;
        uint64_t       epoch = 0u;
        bool           valid = false;
        bool           empty = false;
    };
    struct TileSlot {
        const uint8_t* te         = nullptr;
        uintptr_t      block      = 0u;
        uintptr_t      block_ctrl = 0u;
        uint32_t       revision   = 0u;
        uint32_t       unlock_gen = 0u;
        bool           valid      = false;
        bool           nonempty   = false;
    };

    struct OffscreenGrid {
        const uint8_t* te_beg   = nullptr;
        size_t         n_tiles  = 0u;
        int32_t        def_fill = 0;
        int32_t        abpp     = 0;
        bool           valid    = false;
    };

    static size_t mix_hash(uintptr_t v) noexcept {
        uint64_t x = static_cast<uint64_t>(v) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(x ^ (x >> 29));
    }
    static size_t layer_slot(const uint8_t* layer) noexcept {
        return mix_hash(reinterpret_cast<uintptr_t>(layer)) & (kLayerCacheSize - 1u);
    }
    static size_t tile_slot(const uint8_t* te) noexcept {
        return mix_hash(reinterpret_cast<uintptr_t>(te)) & (kTileMemoSize - 1u);
    }

    void store_layer(const uint8_t* layer, uint64_t epoch, bool empty) noexcept {
        LayerSlot& s = layer_cache_[layer_slot(layer)];
        if (s.layer == layer && s.valid && s.empty != empty) ++stats_.flips;
        s.layer = layer; s.epoch = epoch; s.valid = true; s.empty = empty;
    }

    // ---- raw memory readers (SEH, no C++ objects with destructors) ----

    static bool read_ptr_seh(const uint8_t* base, uint32_t off, const uint8_t*& out) noexcept {
        out = nullptr;
        __try {
            out = *reinterpret_cast<const uint8_t* const*>(base + off);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_u32_seh(const uint8_t* base, uint32_t off, uint32_t& out) noexcept {
        out = 0u;
        __try {
            out = *reinterpret_cast<const uint32_t*>(base + off);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_children_seh(const uint8_t* layer, uint32_t off_beg, uint32_t off_end,
                                  const BoostSharedPtr*& out_beg, size_t& out_cnt) noexcept {
        out_beg = nullptr; out_cnt = 0u;
        __try {
            const auto* b = *reinterpret_cast<const BoostSharedPtr* const*>(layer + off_beg);
            const auto* e = *reinterpret_cast<const BoostSharedPtr* const*>(layer + off_end);
            if (b && e > b && reinterpret_cast<uintptr_t>(b) >= 0x10000u) {
                const ptrdiff_t n = e - b;
                if (n > 0 && n <= 100000) { out_beg = b; out_cnt = static_cast<size_t>(n); }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_child_seh(const BoostSharedPtr* beg, size_t i, const uint8_t*& out) noexcept {
        out = nullptr;
        __try {
            out = reinterpret_cast<const uint8_t*>(beg[i].ptr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // mipmap -> level-0 PWOffscreen grid (same chain as RunningFileHistory's verified walker).
    static bool read_level0_grid_seh(const uint8_t* mipmap, OffscreenGrid& g) noexcept {
        g = OffscreenGrid{};
        __try {
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mipmap + 0x70);
            if (!beg || end <= beg || reinterpret_cast<uintptr_t>(beg) < 0x10000u) return true; // no levels
            const auto* lvl = reinterpret_cast<const uint8_t*>(beg[0].ptr);
            if (!lvl || reinterpret_cast<uintptr_t>(lvl) < 0x10000u) return true;
            const auto* os = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
            if (!os || reinterpret_cast<uintptr_t>(os) < 0x10000u) return true; // no offscreen
            const int32_t tx  = *reinterpret_cast<const int32_t*>(os + 0x90);
            const int32_t ty  = *reinterpret_cast<const int32_t*>(os + 0x94);
            const int32_t ab  = *reinterpret_cast<const int32_t*>(os + 0x9C);
            const int32_t tw  = *reinterpret_cast<const int32_t*>(os + 0xC0);
            const int32_t th  = *reinterpret_cast<const int32_t*>(os + 0xC4);
            const int32_t df  = *reinterpret_cast<const int32_t*>(os + 0xD8);
            const auto*   tb  = *reinterpret_cast<const uint8_t* const*>(os + 0x100);
            const auto*   te  = *reinterpret_cast<const uint8_t* const*>(os + 0x108);
            g.def_fill = df;
            g.abpp     = ab;
            if (!tb || te <= tb) { g.valid = true; return true; }            // zero tiles
            if (tx <= 0 || ty <= 0 || tw != 256 || th != 256) return false; // unknown layout
            const size_t bytes = static_cast<size_t>(te - tb);
            if ((bytes % empty_eye_abi::kTileEntryStride) != 0u) return false;
            const size_t nt = bytes / empty_eye_abi::kTileEntryStride;
            const size_t want = static_cast<size_t>(tx) * static_cast<size_t>(ty);
            g.te_beg  = tb;
            g.n_tiles = std::min(nt, want);
            g.valid   = true;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g = OffscreenGrid{};
            return false;
        }
    }

    static bool read_tile_header_seh(
        const uint8_t* te,
        uintptr_t&     block,
        uintptr_t&     block_ctrl,
        uint32_t&      rev,
        uint32_t&      write_locks
    ) noexcept {
        block = 0u; block_ctrl = 0u; rev = 0u; write_locks = 0u;
        __try {
            write_locks = *reinterpret_cast<const uint32_t*>(te + 0x28);
            rev         = *reinterpret_cast<const uint32_t*>(te + 0x30);
            block       = *reinterpret_cast<const uintptr_t*>(te + 0x38);
            block_ctrl  = *reinterpret_cast<const uintptr_t*>(te + 0x40);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool scan_alpha_seh(const uint8_t* p, size_t len, bool& out_nonzero) noexcept {
        out_nonzero = true;
        __try {
            out_nonzero = alpha_plane_any_nonzero(p, len);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Lock the tile read-only, OR-scan its 256x256 alpha plane, unlock. Never writes tile state.
    // Returns false on failure (caller treats the tile as non-empty).
    bool scan_tile_locked(const uint8_t* te, bool& out_nonempty) noexcept {
        out_nonempty = true;
        if (!bind_.te_lock_read || !bind_.te_unlock_read) return false;
        uint8_t* px = nullptr;
        if (!call_lock_seh(te, px) || !px) return false;
        bool nz = true;
        const bool ok = scan_alpha_seh(px, 256u * 256u, nz);
        call_unlock_seh(te);
        if (!ok) return false;
        out_nonempty = nz;
        return true;
    }

    bool call_lock_seh(const uint8_t* te, uint8_t*& out) noexcept {
        out = nullptr;
        __try {
            out = bind_.te_lock_read(const_cast<uint8_t*>(te));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
    void call_unlock_seh(const uint8_t* te) noexcept {
        __try {
            bind_.te_unlock_read(const_cast<uint8_t*>(te));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool has_prop_seh(const uint8_t* layer, int32_t prop) noexcept {
        if (!bind_.has_prop) return false;
        __try {
            return bind_.has_prop(const_cast<uint8_t*>(layer), prop) != 0u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true; // conservative: unknown -> treat as special (has data)
        }
    }

    bool prop_ptr_nonnull_seh(const uint8_t* layer, int32_t prop) noexcept {
        if (!bind_.get_prop_ptr) return false;
        __try {
            void* p = nullptr;
            bind_.get_prop_ptr(const_cast<uint8_t*>(layer), prop, &p);
            return p != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    // ---- classification ----

    Verdict eval_raster(const uint8_t* layer, PassBudget& budget) noexcept {
        const uint8_t* mipmap = nullptr;
        if (!read_ptr_seh(layer, empty_eye_abi::kLayerMipmap, mipmap)) { ++stats_.faults; return Verdict::HasData; }
        if (!mipmap || reinterpret_cast<uintptr_t>(mipmap) < 0x10000u) {
            // No pixel storage. A layer with other storage at +0x88 is unknown -> keep stock.
            const uint8_t* off88 = nullptr;
            if (!read_ptr_seh(layer, empty_eye_abi::kLayerOff88, off88)) { ++stats_.faults; return Verdict::HasData; }
            return off88 ? Verdict::HasData : Verdict::Empty;
        }
        OffscreenGrid g{};
        if (!read_level0_grid_seh(mipmap, g)) { ++stats_.faults; return Verdict::HasData; }
        if (g.def_fill != 0) return Verdict::HasData;   // uniform non-transparent default fill
        if (!g.valid) return Verdict::Empty;            // mipmap without a level-0 offscreen
        if (g.abpp != 1) return g.n_tiles ? Verdict::HasData : Verdict::Empty; // no alpha plane = opaque
        if (g.n_tiles > 65536u) return Verdict::HasData;

        bool deferred = false;
        for (size_t i = 0u; i < g.n_tiles; ++i) {
            const uint8_t* te = g.te_beg + i * empty_eye_abi::kTileEntryStride;
            const uint32_t ugen_before = tile_unlock_gen(te);
            uintptr_t block = 0u, block_ctrl = 0u;
            uint32_t rev = 0u, write_locks = 0u;
            if (!read_tile_header_seh(te, block, block_ctrl, rev, write_locks)) { ++stats_.faults; return Verdict::HasData; }
            if (block == 0u) continue; // unallocated -> default fill (0 here) -> transparent
            TileSlot& m = tile_memo_[tile_slot(te)];
            if (write_locks == 0u && m.valid && m.te == te && m.block == block &&
                m.block_ctrl == block_ctrl && m.revision == rev && m.unlock_gen == ugen_before) {
                ++stats_.tile_memo_hits;
                if (m.nonempty) return Verdict::HasData;
                continue;
            }
            if (!budget.take_cold_tile()) { deferred = true; continue; }
            bool nonempty = true;
            if (!scan_tile_locked(te, nonempty)) { ++stats_.faults; return Verdict::HasData; }
            ++stats_.tile_scans;
            // Issue #102: never poison tile_memo_ if the tile was write-locked or unlocked mid-scan.
            uintptr_t block_after = 0u, ctrl_after = 0u;
            uint32_t rev_after = 0u, wl_after = 0u;
            const uint32_t ugen_after = tile_unlock_gen(te);
            if (write_locks == 0u && ugen_after == ugen_before &&
                read_tile_header_seh(te, block_after, ctrl_after, rev_after, wl_after) &&
                wl_after == 0u && block_after == block && ctrl_after == block_ctrl && rev_after == rev) {
                m.te         = te;
                m.block      = block;
                m.block_ctrl = block_ctrl;
                m.revision   = rev;
                m.unlock_gen = ugen_after;
                m.valid      = true;
                m.nonempty   = nonempty;
            }
            if (nonempty) return Verdict::HasData;
        }
        return deferred ? Verdict::Deferred : Verdict::Empty;
    }

    Verdict eval_rec(const uint8_t* layer, uint64_t epoch, PassBudget& budget, int32_t depth,
                     const uint8_t** chain) noexcept {
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000u) return Verdict::HasData;
        if (depth > empty_eye_abi::kMaxFolderDepth) return Verdict::HasData;
        for (int32_t i = 0; i < depth; ++i) {
            if (chain[i] == layer) return Verdict::HasData; // cycle guard
        }
        chain[depth] = layer;

        {
            const LayerSlot& s = layer_cache_[layer_slot(layer)];
            if (s.valid && s.layer == layer && s.epoch == epoch) {
                ++stats_.cache_hits;
                return s.empty ? Verdict::Empty : Verdict::HasData;
            }
        }

        uint32_t folder_flags = 0u, flags = 0u;
        if (!read_u32_seh(layer, bind_.off_folder_flags, folder_flags) ||
            !read_u32_seh(layer, empty_eye_abi::kLayerFlags, flags)) {
            ++stats_.faults;
            return Verdict::HasData;
        }

        Verdict v = Verdict::HasData;
        if ((folder_flags & 1u) != 0u) {
            const BoostSharedPtr* beg = nullptr;
            size_t cnt = 0u;
            if (!read_children_seh(layer, bind_.off_children_beg, bind_.off_children_end, beg, cnt)) {
                ++stats_.faults;
                return Verdict::HasData;
            }
            bool any_deferred = false;
            v = Verdict::Empty;
            for (size_t i = 0u; i < cnt; ++i) {
                const uint8_t* ch = nullptr;
                if (!read_child_seh(beg, i, ch)) { ++stats_.faults; v = Verdict::HasData; break; }
                if (!ch) continue;
                const Verdict cv = eval_rec(ch, epoch, budget, depth + 1, chain);
                if (cv == Verdict::HasData) { v = Verdict::HasData; break; }
                if (cv == Verdict::Deferred) any_deferred = true;
            }
            if (v == Verdict::Empty && any_deferred) v = Verdict::Deferred;
        } else if ((flags & 0x10u) != 0u) {
            v = Verdict::HasData; // Paper / Fill / Gradient / Tone / Tonal Correction
        } else if (has_prop_seh(layer, 0x0191) || has_prop_seh(layer, 0x0014) || has_prop_seh(layer, 0x00C8)) {
            // 3D / Vector / Text-Balloon: content is not plain pixels; never dim.
            v = Verdict::HasData;
        } else if (prop_ptr_nonnull_seh(layer, 0x50)) {
            v = Verdict::HasData; // custom draw callback (layer effect / material): keep stock
        } else {
            v = eval_raster(layer, budget);
        }

        if (v == Verdict::Deferred) {
            ++stats_.deferred;
        } else {
            store_layer(layer, epoch, v == Verdict::Empty);
        }
        return v;
    }

    Bindings               bind_{};
    std::vector<LayerSlot> layer_cache_;
    std::vector<TileSlot>  tile_memo_;
    std::atomic<uint32_t>  unlock_gen_[kTileMemoSize]{};
    EmptyLayerEyeStats     stats_{};
};

// ============================================================================
// Live adapter: maps URLayerListView items to PWLayer* and applies/restores the transient dim.
// UI thread only.
// ============================================================================
class EmptyLayerEyeView {
public:
    struct Patch {
        uint8_t* item  = nullptr;
        uint32_t state = 0u;
    };

    // Build { [layer + 0xE8] -> layer } over the live tree (bounded, SEH-safe).
    bool rebuild_key_map(const uint8_t* root, const EmptyLayerEyeEngine::Bindings& b) noexcept {
        keys_.clear();
        if (!root) return false;
        stack_.clear();
        stack_.push_back(root);
        size_t visited = 0u;
        while (!stack_.empty() && visited < 20000u) {
            const uint8_t* n = stack_.back();
            stack_.pop_back();
            ++visited;
            const uint8_t* key = nullptr;
            const BoostSharedPtr* beg = nullptr;
            size_t cnt = 0u;
            if (!read_node_seh(n, b, key, beg, cnt)) continue;
            if (key) keys_.push_back(KeyEntry{ key, n });
            for (size_t i = 0u; i < cnt && stack_.size() < 20000u; ++i) {
                const uint8_t* ch = nullptr;
                if (read_child_ptr_seh(beg, i, ch) && ch && reinterpret_cast<uintptr_t>(ch) >= 0x10000u) {
                    stack_.push_back(ch);
                }
            }
        }
        std::sort(keys_.begin(), keys_.end(), [](const KeyEntry& a, const KeyEntry& c) noexcept { return a.key < c.key; });
        return true;
    }

    const uint8_t* layer_for_key(const uint8_t* key) const noexcept {
        if (!key) return nullptr;
        auto it = std::lower_bound(keys_.begin(), keys_.end(), key,
            [](const KeyEntry& e, const uint8_t* k) noexcept { return e.key < k; });
        if (it == keys_.end() || it->key != key) return nullptr;
        // Ambiguous keys (shared sub-object) are never trusted.
        auto nx = it + 1;
        if (nx != keys_.end() && nx->key == key) return nullptr;
        return it->layer;
    }

    size_t key_count() const noexcept { return keys_.size(); }

    static bool read_items_seh(const uint8_t* view, uint8_t*& out_beg, size_t& out_cnt) noexcept {
        out_beg = nullptr; out_cnt = 0u;
        __try {
            auto* b = *reinterpret_cast<uint8_t* const*>(view + empty_eye_abi::kViewItemsBeg);
            auto* e = *reinterpret_cast<uint8_t* const*>(view + empty_eye_abi::kViewItemsEnd);
            if (!b || e <= b || reinterpret_cast<uintptr_t>(b) < 0x10000u) return true;
            const size_t bytes = static_cast<size_t>(e - b);
            if ((bytes % empty_eye_abi::kItemStride) != 0u) return false;
            const size_t n = bytes / empty_eye_abi::kItemStride;
            if (n > empty_eye_abi::kMaxItems) return false;
            out_beg = b; out_cnt = n;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_item_seh(const uint8_t* item, uint32_t& state, uint32_t& row_flags, const uint8_t*& key) noexcept {
        state = 0u; row_flags = 0u; key = nullptr;
        __try {
            state     = *reinterpret_cast<const uint32_t*>(item + empty_eye_abi::kItemEyeState);
            row_flags = *reinterpret_cast<const uint32_t*>(item + empty_eye_abi::kItemRowFlags);
            key       = *reinterpret_cast<const uint8_t* const*>(item + empty_eye_abi::kItemLayerKey);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool write_state_seh(uint8_t* item, uint32_t state) noexcept {
        __try {
            *reinterpret_cast<uint32_t*>(item + empty_eye_abi::kItemEyeState) = state;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Evaluate every full-strength eye in `view` and (if apply) patch empty ones to CSP's dimmed state.
    // Returns the number of items whose empty/non-empty verdict flipped since the last pass.
    struct PassResult {
        size_t patched   = 0u;
        size_t flips     = 0u;
        bool   deferred  = false;
        bool   ok        = false;
    };

    PassResult run_pass(const uint8_t* view, EmptyLayerEyeEngine& eng, uint64_t epoch,
                        EmptyLayerEyeEngine::PassBudget& budget, bool apply) noexcept {
        PassResult r{};
        patches_.clear();
        patched_view_      = nullptr;
        patched_items_beg_ = nullptr;
        patched_items_cnt_ = 0u;
        uint8_t* items = nullptr;
        size_t n = 0u;
        if (!read_items_seh(view, items, n) || !items) return r;
        patched_view_      = view;
        patched_items_beg_ = items;
        patched_items_cnt_ = n;
        auto& st = eng.stats();
        for (size_t i = 0u; i < n; ++i) {
            uint8_t* item = items + i * empty_eye_abi::kItemStride;
            uint32_t state = 0u, row_flags = 0u;
            const uint8_t* key = nullptr;
            if (!read_item_seh(item, state, row_flags, key)) { ++st.faults; continue; }
            const uint32_t dim_state = dim_eye_state_for_empty(state, row_flags);
            if (dim_state == state) continue; // hidden / already dim / special rows stay stock
            if (apply) ++st.items_seen;
            const uint8_t* layer = layer_for_key(key);
            if (!layer) { if (apply) ++st.unmapped; continue; }
            bool prev_empty = false;
            const bool had_prev = eng.last_known_empty(layer, prev_empty);
            const auto v = eng.evaluate(layer, epoch, budget);
            if (v == EmptyLayerEyeEngine::Verdict::Deferred) {
                r.deferred = true;
                if (apply) ++st.non_empty;
                continue;
            }
            const bool empty = (v == EmptyLayerEyeEngine::Verdict::Empty);
            if (had_prev && prev_empty != empty) ++r.flips;
            if (!empty) { if (apply) ++st.non_empty; continue; }
            if (!apply) continue;
            ++st.dimmed;
            if (write_state_seh(item, dim_state)) {
                patches_.push_back(Patch{ item, state });
                ++r.patched;
            }
        }
        r.ok = true;
        return r;
    }

    // Restore every patched item state (call right after CSP's Draw returns, or on unwind).
    void restore() noexcept {
        if (!patches_.empty()) {
            uint8_t* cur_items = nullptr;
            size_t cur_n = 0u;
            const bool same_vec = patched_view_ &&
                                  read_items_seh(patched_view_, cur_items, cur_n) &&
                                  cur_items == patched_items_beg_ &&
                                  cur_n == patched_items_cnt_;
            if (same_vec) {
                for (auto it = patches_.rbegin(); it != patches_.rend(); ++it) {
                    write_state_seh(it->item, it->state);
                }
            }
            patches_.clear();
        }
        patched_view_      = nullptr;
        patched_items_beg_ = nullptr;
        patched_items_cnt_ = 0u;
    }

    size_t pending_patches() const noexcept { return patches_.size(); }

private:
    struct KeyEntry {
        const uint8_t* key   = nullptr;
        const uint8_t* layer = nullptr;
    };

    static bool read_node_seh(const uint8_t* n, const EmptyLayerEyeEngine::Bindings& b,
                              const uint8_t*& key, const BoostSharedPtr*& beg, size_t& cnt) noexcept {
        key = nullptr; beg = nullptr; cnt = 0u;
        __try {
            key = *reinterpret_cast<const uint8_t* const*>(n + empty_eye_abi::kLayerItemKey);
            const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(n + b.off_children_beg);
            const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(n + b.off_children_end);
            if (cb && ce > cb && reinterpret_cast<uintptr_t>(cb) >= 0x10000u && (ce - cb) <= 100000) {
                beg = cb;
                cnt = static_cast<size_t>(ce - cb);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_child_ptr_seh(const BoostSharedPtr* beg, size_t i, const uint8_t*& out) noexcept {
        out = nullptr;
        __try {
            out = reinterpret_cast<const uint8_t*>(beg[i].ptr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    std::vector<KeyEntry>       keys_;
    std::vector<const uint8_t*> stack_;
    std::vector<Patch>          patches_;
    const uint8_t*              patched_view_      = nullptr;
    const uint8_t*              patched_items_beg_ = nullptr;
    size_t                      patched_items_cnt_ = 0u;
};

// Pure recheck invalidation predicate (Issue #102): also triggers when a prior clipped thumbnail
// Draw consumed a flip into layer_cache_ without repainting the eye column.
inline bool empty_eye_should_invalidate(bool force_repaint, const EmptyLayerEyeView::PassResult& pr) noexcept {
    return force_repaint || (pr.ok && (pr.flips > 0u || pr.deferred));
}

// Per-generation HWND_MESSAGE host for coalesced, thread-safe UI recheck delivery (Issue #102).
// Avoids posting to Generation 0's message window (which drops unknown messages across hot-reloads)
// and registers a per-generation unique window class cleaned up with UnregisterClassW on teardown.
class EmptyEyeMsgHost {
public:
    using RecheckFn = void(*)() noexcept;
    static constexpr UINT     kMsgRecheck       = WM_APP + 0x7A;
    static constexpr uint64_t kStuckPostResetMs = 250u;

    EmptyEyeMsgHost() noexcept = default;
    ~EmptyEyeMsgHost() noexcept {
        if (!process_detaching_.load(std::memory_order_acquire)) {
            destroy();
        }
    }
    EmptyEyeMsgHost(const EmptyEyeMsgHost&) = delete;
    EmptyEyeMsgHost& operator=(const EmptyEyeMsgHost&) = delete;

    // I-TEARDOWN: skip DestroyWindow/UnregisterClassW during process-terminating static destruction.
    void mark_process_detaching() noexcept {
        process_detaching_.store(true, std::memory_order_release);
    }

    bool ensure_created_on_ui_thread(RecheckFn cb) noexcept {
        cb_.store(cb, std::memory_order_release);
        HWND cur = hwnd_.load(std::memory_order_acquire);
        if (cur && IsWindow(cur)) return true;

        HINSTANCE hinst = GetModuleHandleW(nullptr);
        wchar_t cls[64]{};
        std::swprintf(cls, 64, L"CSPTurboEmptyEyeMsg_%p_%p",
                      reinterpret_cast<const void*>(&EmptyEyeMsgHost::wnd_proc),
                      reinterpret_cast<const void*>(this));

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = &EmptyEyeMsgHost::wnd_proc;
        wc.hInstance     = hinst;
        wc.lpszClassName = cls;
        const ATOM atom = RegisterClassExW(&wc);
        if (atom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        HWND w = CreateWindowExW(0, cls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, this);
        if (!w) {
            UnregisterClassW(cls, hinst);
            return false;
        }
        wcsncpy_s(class_name_, 64, cls, _TRUNCATE);
        hinst_ = hinst;
        posted_.store(false, std::memory_order_release);
        hwnd_.store(w, std::memory_order_release);
        return true;
    }

    bool post() noexcept {
        HWND w = hwnd_.load(std::memory_order_acquire);
        if (!w || !IsWindow(w)) return false;
        const uint64_t now = GetTickCount64();
        if (posted_.exchange(true, std::memory_order_acq_rel)) {
            const uint64_t prev = last_post_ms_.load(std::memory_order_relaxed);
            if (now >= prev && (now - prev) < kStuckPostResetMs) {
                return false; // already queued cleanly
            }
        }
        last_post_ms_.store(now, std::memory_order_relaxed);
        if (!PostMessageW(w, kMsgRecheck, 0, 0)) {
            posted_.store(false, std::memory_order_release);
            return false;
        }
        return true;
    }

    void clear_posted() noexcept {
        posted_.store(false, std::memory_order_release);
    }

    void destroy() noexcept {
        cb_.store(nullptr, std::memory_order_release);
        posted_.store(false, std::memory_order_release);
        HWND w = hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (w && IsWindow(w)) {
            DestroyWindow(w);
        }
        if (class_name_[0] != L'\0') {
            UnregisterClassW(class_name_, hinst_);
            class_name_[0] = L'\0';
        }
        hinst_ = nullptr;
    }

    HWND hwnd() const noexcept { return hwnd_.load(std::memory_order_acquire); }
    const wchar_t* class_name() const noexcept { return class_name_; }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            if (msg == WM_NCCREATE) {
                auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
                if (cs && cs->lpCreateParams) {
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (msg == kMsgRecheck) {
                auto* self = reinterpret_cast<EmptyEyeMsgHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (self) {
                    self->posted_.store(false, std::memory_order_release);
                    if (const RecheckFn fn = self->cb_.load(std::memory_order_acquire)) {
                        fn();
                    }
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    std::atomic<HWND>      hwnd_{nullptr};
    std::atomic<RecheckFn> cb_{nullptr};
    std::atomic<bool>      posted_{false};
    std::atomic<uint64_t>  last_post_ms_{0u};
    std::atomic<bool>      process_detaching_{false};
    HINSTANCE              hinst_ = nullptr;
    wchar_t                class_name_[64]{};
};

} // namespace csp_turbo
